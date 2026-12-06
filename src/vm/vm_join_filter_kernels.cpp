#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../runtime/like_match.hpp"
#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "vm_internal.hpp"
#include "vm_scan_kernels.hpp"

namespace modern_sqlite {
namespace {

using vm_detail::FastFilteredScanAggPlan;
using vm_detail::FastFilterPred;
using vm_detail::FastGlobalAggOp;
using vm_detail::FastGroupRow;
using vm_detail::FastGroupValue;
using vm_detail::FastHashJoinAggPlan;
using vm_detail::FastKernelKind;
using vm_detail::FastReadColumn;
using vm_detail::FastReadSourceKind;
using vm_detail::FastStreamKind;
using vm_detail::FastWindowQueryPlan;
using vm_detail::JoinAggTerm;
using vm_detail::kMaxFastAggregates;
using vm_detail::kMaxFastFilterPreds;
using vm_detail::kMaxFastReadCols;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeWindow;
using vm_detail::RuntimeWindowInvocation;
using vm_detail::VmError;
using vm_detail::VmFastKernelPlan;

inline constexpr std::uint32_t kMaxInlineFieldIndex = 128U;
inline constexpr std::size_t kMaxFastHashJoinBuildRows = 65'536U;
inline constexpr std::size_t kMaxFastWindowRows = 250'000U;
inline constexpr std::size_t kMaximumLikePatternBytes = 50'000U;

[[nodiscard]] inline bool IsFastBuiltinAggregate(BuiltinAggregateKind kind) noexcept {
  return kind == BuiltinAggregateKind::kCount || kind == BuiltinAggregateKind::kSum ||
         kind == BuiltinAggregateKind::kTotal || kind == BuiltinAggregateKind::kMinimum ||
         kind == BuiltinAggregateKind::kMaximum || kind == BuiltinAggregateKind::kAverage;
}

[[nodiscard]] inline bool IsBtreeReadCursor(const BytecodeProgram& program, CursorId id) noexcept {
  const auto storage = program.cursor(id).storage;
  return storage == CursorStorageKind::kRowIdTable || storage == CursorStorageKind::kIndex;
}

[[nodiscard]] inline bool IsSupportedIntBinaryOp(BinaryOperation op) noexcept {
  return op == BinaryOperation::kAdd || op == BinaryOperation::kSubtract ||
         op == BinaryOperation::kMultiply;
}

[[nodiscard]] inline bool ApplyFastIntBinaryOp(BinaryOperation op, std::int64_t lhs,
                                               std::int64_t rhs, std::int64_t& out) noexcept {
  switch (op) {
    case BinaryOperation::kAdd:
      if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
          (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs)) {
        return false;
      }
      out = lhs + rhs;
      return true;
    case BinaryOperation::kSubtract:
      if ((rhs < 0 && lhs > std::numeric_limits<std::int64_t>::max() + rhs) ||
          (rhs > 0 && lhs < std::numeric_limits<std::int64_t>::min() + rhs)) {
        return false;
      }
      out = lhs - rhs;
      return true;
    case BinaryOperation::kMultiply: {
      if (lhs == 0 || rhs == 0) {
        out = 0;
        return true;
      }
      if (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1) {
        return false;
      }
      if (rhs == std::numeric_limits<std::int64_t>::min() && lhs == -1) {
        return false;
      }
      const auto prod = static_cast<std::int64_t>(static_cast<std::uint64_t>(lhs) *
                                                  static_cast<std::uint64_t>(rhs));
      if (prod / rhs != lhs) {
        return false;
      }
      out = prod;
      return true;
    }
    default:
      return false;
  }
}

[[nodiscard]] inline bool StepFastIntAgg(BuiltinAggregateKind kind, FastAggregateAccum& acc,
                                         std::int64_t val, bool is_null) noexcept {
  if (kind == BuiltinAggregateKind::kCount) {
    if (!is_null) {
      if (acc.count == std::numeric_limits<std::int64_t>::max()) {
        return false;
      }
      ++acc.count;
    }
    acc.active = true;
    return true;
  }
  if (is_null) {
    acc.active = true;
    return true;
  }
  if (kind == BuiltinAggregateKind::kSum || kind == BuiltinAggregateKind::kTotal ||
      kind == BuiltinAggregateKind::kAverage) {
    if ((val > 0 && acc.value > std::numeric_limits<std::int64_t>::max() - val) ||
        (val < 0 && acc.value < std::numeric_limits<std::int64_t>::min() - val) ||
        acc.count == std::numeric_limits<std::int64_t>::max()) {
      return false;
    }
    acc.value += val;
    ++acc.count;
    acc.active = true;
    return true;
  }
  if (kind == BuiltinAggregateKind::kMinimum) {
    if (!acc.has_value || val < acc.value) {
      acc.value = val;
      acc.has_value = true;
    }
    acc.active = true;
    return true;
  }
  if (kind == BuiltinAggregateKind::kMaximum) {
    if (!acc.has_value || val > acc.value) {
      acc.value = val;
      acc.has_value = true;
    }
    acc.active = true;
    return true;
  }
  return false;
}

[[nodiscard]] inline std::int64_t SignExtendByte(std::uint8_t b) noexcept {
  return (b & 0x80U) != 0U ? (static_cast<std::int64_t>(b) - 256) : static_cast<std::int64_t>(b);
}

[[nodiscard]] inline bool TryDecodeRecordFieldsFast(
    ByteView encoded, std::uint32_t need_mask, const std::array<std::uint8_t, 32>& field_to_slot,
    FastRecordScalar* out, bool allow_format4_ints) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (len < 2U) {
    return false;
  }
  const auto hdr = std::to_integer<std::uint8_t>(base[0]);
  if (hdr >= 0x80U || hdr < 2U || hdr > len) {
    return false;
  }
  std::size_t pos = 1U;
  std::size_t offset = hdr;
  std::uint32_t field = 0U;
  std::uint32_t remaining = need_mask;
  while (pos < hdr && remaining != 0U) {
    const auto st = std::to_integer<std::uint8_t>(base[pos]);
    if (st >= 0x80U || st == 10U || st == 11U || (!allow_format4_ints && (st == 8U || st == 9U))) {
      return false;
    }
    std::size_t sz = 0U;
    if (st >= 12U) {
      sz = static_cast<std::size_t>((st - 12U) >> 1U);
    } else {
      static constexpr std::array<std::uint8_t, 10> kSizes = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
      sz = kSizes[st];
    }
    if (offset + sz > len || (pos + 1U == hdr && offset + sz != len)) {
      return false;
    }
    if (field < 32U && ((remaining >> field) & 1U) != 0U) {
      remaining &= ~(1U << field);
      FastRecordScalar& dst = out[field_to_slot[field]];
      if (st == 0U) {
        dst.kind = FastRecordScalarKind::kNull;
      } else if (st == 8U || st == 9U) {
        dst.kind = FastRecordScalarKind::kInteger;
        dst.integer_value = static_cast<std::int64_t>(st - 8U);
      } else if (st <= 6U) {
        const std::byte* const p = base + offset;
        std::int64_t v = 0;
        switch (st) {
          case 1U:
            v = SignExtendByte(std::to_integer<std::uint8_t>(p[0]));
            break;
          case 2U: {
            std::uint16_t raw = 0U;
            std::memcpy(&raw, p, sizeof(raw));
            const std::uint16_t be =
                std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
            v = static_cast<std::int16_t>(be);
            break;
          }
          case 3U: {
            const std::int64_t b0 = SignExtendByte(std::to_integer<std::uint8_t>(p[0]));
            const std::uint64_t u =
                (std::bit_cast<std::uint64_t>(b0) << 16U) |
                (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 8U) |
                static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2]));
            v = std::bit_cast<std::int64_t>(u);
            break;
          }
          case 4U: {
            std::uint32_t raw = 0U;
            std::memcpy(&raw, p, sizeof(raw));
            const std::uint32_t be =
                std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
            v = static_cast<std::int32_t>(be);
            break;
          }
          case 5U: {
            const std::int64_t b0 = SignExtendByte(std::to_integer<std::uint8_t>(p[0]));
            std::uint32_t low = 0U;
            std::memcpy(&low, p + 2U, sizeof(low));
            const std::uint32_t low_be =
                std::endian::native == std::endian::little ? std::byteswap(low) : low;
            const std::uint64_t u =
                (std::bit_cast<std::uint64_t>(b0) << 40U) |
                (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 32U) |
                static_cast<std::uint64_t>(low_be);
            v = std::bit_cast<std::int64_t>(u);
            break;
          }
          default: {
            std::uint64_t raw = 0U;
            std::memcpy(&raw, p, sizeof(raw));
            const std::uint64_t be =
                std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
            v = std::bit_cast<std::int64_t>(be);
            break;
          }
        }
        dst.kind = FastRecordScalarKind::kInteger;
        dst.integer_value = v;
      } else if (st == 7U) {
        dst.kind = FastRecordScalarKind::kReal;
      } else {
        dst.kind = (st & 1U) != 0U ? FastRecordScalarKind::kText : FastRecordScalarKind::kBlob;
        dst.bytes_value = ByteView{base + offset, sz};
      }
    }
    offset += sz;
    ++pos;
    ++field;
  }
  if (remaining != 0U) {
    if (pos < hdr || offset != len) {
      return false;
    }
    while (remaining != 0U) {
      const auto bit = static_cast<unsigned>(std::countr_zero(remaining));
      remaining &= remaining - 1U;
      out[field_to_slot[bit]].kind = FastRecordScalarKind::kMissing;
    }
  }
  return true;
}

struct CompiledLikePred {
  std::string_view full_pattern{};
  std::array<unsigned char, 64> prefix_lower{};
  std::uint64_t wildcard_mask = 0U;
  std::size_t prefix_len = 0U;
  bool is_ascii_prefix_pct = false;
  bool is_match_all = false;
};

[[nodiscard]] inline CompiledLikePred CompileLikePattern(std::string_view raw) noexcept {
  CompiledLikePred out{};
  out.full_pattern = runtime_detail::TruncateAtNulFast(raw);
  const std::string_view pat = out.full_pattern;
  if (pat.empty()) {
    return out;
  }
  if (pat.back() == '%') {
    std::size_t plen = pat.size() - 1U;
    while (plen > 0U && pat[plen - 1U] == '%') {
      --plen;
    }
    if (plen <= out.prefix_lower.size()) {
      bool all_ascii = true;
      std::uint64_t wmask = 0U;
      for (std::size_t i = 0U; i < plen; ++i) {
        const auto ch = static_cast<unsigned char>(pat[i]);
        if (ch >= 0x80U || ch == '%') {
          all_ascii = false;
          break;
        }
        if (ch == '_') {
          wmask |= (std::uint64_t{1U} << i);
        } else {
          out.prefix_lower[i] = runtime_detail::kAsciiLowerTable[ch];
        }
      }
      if (all_ascii) {
        out.prefix_len = plen;
        out.wildcard_mask = wmask;
        out.is_ascii_prefix_pct = true;
        out.is_match_all = (plen == 0U);
      }
    }
  }
  return out;
}

[[nodiscard]] inline bool EvalCompiledLike(const CompiledLikePred& cp, ByteView raw) noexcept {
  if (cp.is_ascii_prefix_pct) {
    if (cp.is_match_all) {
      return true;
    }
    const std::size_t plen = cp.prefix_len;
    if (raw.size() < plen) {
      return false;
    }
    const auto* const data = reinterpret_cast<const unsigned char*>(raw.data());
    if (cp.wildcard_mask == 0U) {
      if (runtime_detail::kAsciiLowerTable[data[plen - 1U]] != cp.prefix_lower[plen - 1U]) {
        return false;
      }
      for (std::size_t i = 0U; i + 1U < plen; ++i) {
        if (runtime_detail::kAsciiLowerTable[data[i]] != cp.prefix_lower[i]) {
          return false;
        }
      }
      return true;
    }
    for (std::size_t i = 0U; i < plen; ++i) {
      const unsigned char c = data[i];
      if (((cp.wildcard_mask >> i) & 1U) != 0U) {
        if (c == 0U) {
          return false;
        }
        if (c >= 0x80U) [[unlikely]] {
          const std::string_view txt = runtime_detail::TruncateAtNulFast(
              std::string_view{reinterpret_cast<const char*>(raw.data()), raw.size()});
          return runtime_detail::MatchLikeUtf8(cp.full_pattern, txt);
        }
      } else if (runtime_detail::kAsciiLowerTable[c] != cp.prefix_lower[i]) {
        return false;
      }
    }
    return true;
  }
  const std::string_view txt = runtime_detail::TruncateAtNulFast(
      std::string_view{reinterpret_cast<const char*>(raw.data()), raw.size()});
  return runtime_detail::MatchLikeUtf8(cp.full_pattern, txt);
}

[[nodiscard]] std::optional<FastReadColumn> TryDecodeReadSource(const BytecodeProgram& program,
                                                                CursorId cursor,
                                                                const Instruction& insn,
                                                                RegisterId& out_reg) noexcept {
  if (const auto* rr = std::get_if<ReadRowIdInstruction>(&insn); rr != nullptr) {
    if (rr->cursor != cursor) {
      return std::nullopt;
    }
    out_reg = rr->output;
    return FastReadColumn{.kind = FastReadSourceKind::kRowId, .record_field = 0};
  }
  if (const auto* rf = std::get_if<ReadFieldInstruction>(&insn); rf != nullptr) {
    if (rf->cursor != cursor || rf->missing_value_affinity.has_value()) {
      return std::nullopt;
    }
    const ReadCursorDescriptor& cdesc = program.cursor(cursor);
    if (rf->field.value() >= cdesc.fields.size()) {
      return std::nullopt;
    }
    const CursorFieldSource& src = cdesc.fields[rf->field.value()];
    if (src.kind == CursorFieldSourceKind::kRowId) {
      out_reg = rf->output;
      return FastReadColumn{.kind = FastReadSourceKind::kRowId, .record_field = 0};
    }
    if (src.kind == CursorFieldSourceKind::kRecordField &&
        src.record_field <= kMaxInlineFieldIndex &&
        src.missing_value_kind == MissingFieldValueKind::kNull) {
      out_reg = rf->output;
      return FastReadColumn{.kind = FastReadSourceKind::kRecordField,
                            .record_field = src.record_field};
    }
  }
  return std::nullopt;
}

[[nodiscard]] inline FastRecordScalar ReadFastColumn(ByteView payload, std::int64_t rowid,
                                                     bool has_rowid, const FastReadColumn& col,
                                                     bool allow_format4) noexcept {
  if (col.kind == FastReadSourceKind::kRowId) {
    if (!has_rowid) {
      return {};
    }
    return FastRecordScalar{
        .kind = FastRecordScalarKind::kInteger,
        .integer_value = rowid,
    };
  }
  return TryReadInlineRecordField(payload, col.record_field, allow_format4);
}

[[nodiscard]] std::uint8_t FindOrAddReadCol(std::array<FastReadColumn, kMaxFastReadCols>& cols,
                                            std::uint8_t& count,
                                            const FastReadColumn& target) noexcept {
  for (std::uint8_t i = 0U; i < count; ++i) {
    if (cols[i].kind == target.kind && cols[i].record_field == target.record_field) {
      return i;
    }
  }
  if (count >= kMaxFastReadCols) {
    return static_cast<std::uint8_t>(kMaxFastReadCols);
  }
  const std::uint8_t slot = count++;
  cols[slot] = target;
  return slot;
}

[[nodiscard]] inline std::uint64_t MixHash64(std::int64_t key) noexcept {
  auto x = std::bit_cast<std::uint64_t>(key);
  x ^= x >> 30U;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27U;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31U;
  return x;
}

[[nodiscard]] inline std::uint64_t HashTextKey(std::string_view s) noexcept {
  if (s.size() <= 8U) {
    std::uint64_t v = 0U;
    if (!s.empty()) {
      std::memcpy(&v, s.data(), s.size());
    }
    return MixHash64(
        std::bit_cast<std::int64_t>(v ^ (static_cast<std::uint64_t>(s.size()) << 56U)));
  }
  std::uint64_t h = 14695981039346656037ULL ^ s.size();
  const auto* p = reinterpret_cast<const unsigned char*>(s.data());
  std::size_t n = s.size();
  while (n >= 8U) {
    std::uint64_t chunk = 0U;
    std::memcpy(&chunk, p, sizeof(chunk));
    h ^= chunk;
    h *= 1099511628211ULL;
    p += 8U;
    n -= 8U;
  }
  while (n-- > 0U) {
    h ^= *p++;
    h *= 1099511628211ULL;
  }
  return MixHash64(std::bit_cast<std::int64_t>(h));
}

[[nodiscard]] inline SqlComparison CommuteComparison(SqlComparison cmp) noexcept {
  switch (cmp) {
    case SqlComparison::kLess:
      return SqlComparison::kGreater;
    case SqlComparison::kLessEqual:
      return SqlComparison::kGreaterEqual;
    case SqlComparison::kGreater:
      return SqlComparison::kLess;
    case SqlComparison::kGreaterEqual:
      return SqlComparison::kLessEqual;
    default:
      return cmp;
  }
}

[[nodiscard]] inline bool EvalIntComparison(SqlComparison cmp, std::int64_t lhs,
                                            std::int64_t rhs) noexcept {
  switch (cmp) {
    case SqlComparison::kEqual:
      return lhs == rhs;
    case SqlComparison::kNotEqual:
      return lhs != rhs;
    case SqlComparison::kLess:
      return lhs < rhs;
    case SqlComparison::kLessEqual:
      return lhs <= rhs;
    case SqlComparison::kGreater:
      return lhs > rhs;
    case SqlComparison::kGreaterEqual:
      return lhs >= rhs;
    default:
      return false;
  }
}

[[nodiscard]] inline bool EqualsAsciiCaseInsensitive(std::string_view a,
                                                     std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < a.size(); ++i) {
    if (runtime_detail::kAsciiLowerTable[static_cast<unsigned char>(a[i])] !=
        runtime_detail::kAsciiLowerTable[static_cast<unsigned char>(b[i])]) {
      return false;
    }
  }
  return true;
}

// ============================================================================
// Analyzer 1: Filtered / LIKE Global Scan Aggregate (kFastFilteredScanAgg)
// ============================================================================
[[nodiscard]] bool TryAnalyzeFilteredScanAgg(const BytecodeProgram& program,
                                             std::span<const RuntimeAggregate> aggregates,
                                             VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || !program.write_cursors().empty() || !program.sorters().empty() ||
      !program.relations().empty() || !program.windows().empty() || aggregates.empty()) {
    return false;
  }
  for (std::size_t next_idx = 0U; next_idx < insns.size(); ++next_idx) {
    const auto* next = std::get_if<NextInstruction>(&insns[next_idx]);
    if (next == nullptr) {
      continue;
    }
    const std::uint32_t loop_pc = next->next_target.value();
    if (loop_pc >= next_idx || !IsBtreeReadCursor(program, next->cursor)) {
      continue;
    }

    FastFilteredScanAggPlan plan{};
    plan.cursor = next->cursor;
    plan.loop_pc = loop_pc;
    plan.next_pc = static_cast<std::uint32_t>(next_idx);

    constexpr std::size_t kMaxRegs = 64U;
    std::array<std::uint8_t, kMaxRegs> reg_to_col{};
    reg_to_col.fill(0xFFU);
    std::array<std::optional<ConstantId>, kMaxRegs> reg_to_const{};

    bool valid = true;
    std::size_t pos = loop_pc;
    while (pos < next_idx) {
      RegisterId read_reg{0};
      if (const auto src = TryDecodeReadSource(program, next->cursor, insns[pos], read_reg);
          src.has_value()) {
        if (read_reg.value() >= kMaxRegs) {
          valid = false;
          break;
        }
        const std::uint8_t slot = FindOrAddReadCol(plan.read_cols, plan.read_col_count, *src);
        if (slot >= kMaxFastReadCols) {
          valid = false;
          break;
        }
        reg_to_col[read_reg.value()] = slot;
        reg_to_const[read_reg.value()].reset();
        ++pos;
        continue;
      }
      if (const auto* lc = std::get_if<LoadConstantInstruction>(&insns[pos]); lc != nullptr) {
        if (lc->output.value() >= kMaxRegs) {
          valid = false;
          break;
        }
        reg_to_const[lc->output.value()] = lc->constant;
        reg_to_col[lc->output.value()] = 0xFFU;
        ++pos;
        continue;
      }
      if (const auto* cmp = std::get_if<CompareInstruction>(&insns[pos]); cmp != nullptr) {
        if (pos + 1U >= next_idx || plan.pred_count >= kMaxFastFilterPreds ||
            cmp->left.value() >= kMaxRegs || cmp->right.value() >= kMaxRegs ||
            program.symbol(cmp->collation) != BinaryCollation().name() ||
            (cmp->affinity != TypeAffinity::kNone && cmp->affinity != TypeAffinity::kInteger &&
             cmp->affinity != TypeAffinity::kNumeric) ||
            cmp->comparison == SqlComparison::kIs || cmp->comparison == SqlComparison::kIsNot) {
          valid = false;
          break;
        }
        const auto* jif = std::get_if<JumpIfInstruction>(&insns[pos + 1U]);
        if (jif == nullptr || jif->input != cmp->output ||
            jif->condition != JumpCondition::kIfFalseOrNull || jif->target.value() != next_idx) {
          valid = false;
          break;
        }
        const std::uint8_t lcol = reg_to_col[cmp->left.value()];
        const std::uint8_t rcol = reg_to_col[cmp->right.value()];
        const auto lconst = reg_to_const[cmp->left.value()];
        const auto rconst = reg_to_const[cmp->right.value()];
        if (lcol != 0xFFU && rconst.has_value() &&
            program.constant(*rconst).type() == SqlValueType::kInteger) {
          plan.preds[plan.pred_count++] = FastFilterPred{
              .kind = FastFilterPred::Kind::kIntCompare,
              .read_col_slot = lcol,
              .comparison = cmp->comparison,
              .int_const = SqlValueAccess::Integer(program.constant(*rconst)),
          };
        } else if (rcol != 0xFFU && lconst.has_value() &&
                   program.constant(*lconst).type() == SqlValueType::kInteger) {
          plan.preds[plan.pred_count++] = FastFilterPred{
              .kind = FastFilterPred::Kind::kIntCompare,
              .read_col_slot = rcol,
              .comparison = CommuteComparison(cmp->comparison),
              .int_const = SqlValueAccess::Integer(program.constant(*lconst)),
          };
        } else {
          valid = false;
          break;
        }
        pos += 2U;
        continue;
      }
      if (const auto* call = std::get_if<CallScalarInstruction>(&insns[pos]); call != nullptr) {
        if (pos + 1U >= next_idx || plan.pred_count >= kMaxFastFilterPreds ||
            call->argument_count != 2U || call->first_argument.value() + 1U >= kMaxRegs ||
            !EqualsAsciiCaseInsensitive(program.symbol(call->function), "like")) {
          valid = false;
          break;
        }
        const auto* jif = std::get_if<JumpIfInstruction>(&insns[pos + 1U]);
        if (jif == nullptr || jif->input != call->output ||
            jif->condition != JumpCondition::kIfFalseOrNull || jif->target.value() != next_idx) {
          valid = false;
          break;
        }
        const auto pat_const = reg_to_const[call->first_argument.value()];
        const std::uint8_t text_col = reg_to_col[call->first_argument.value() + 1U];
        if (!pat_const.has_value() || text_col == 0xFFU) {
          valid = false;
          break;
        }
        const SqlValue& pat_val = program.constant(*pat_const);
        if (pat_val.type() != SqlValueType::kText ||
            SqlValueAccess::Text(pat_val).bytes().size() > kMaximumLikePatternBytes) {
          valid = false;
          break;
        }
        plan.preds[plan.pred_count++] = FastFilterPred{
            .kind = FastFilterPred::Kind::kTextLike,
            .read_col_slot = text_col,
            .pattern_const = *pat_const,
        };
        pos += 2U;
        continue;
      }
      if (const auto* step = std::get_if<StepAggregateInstruction>(&insns[pos]); step != nullptr) {
        if (step->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          valid = false;
          break;
        }
        const std::uint32_t agg_idx = step->aggregate.value();
        const AggregateDescriptor& adesc = program.aggregate(step->aggregate);
        const BuiltinAggregateKind bkind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
          valid = false;
          break;
        }
        FastGlobalAggOp op{};
        op.aggregate_index = agg_idx;
        op.kind = bkind;
        if (adesc.argument_count == 1U) {
          if (step->first_argument.value() >= kMaxRegs ||
              reg_to_col[step->first_argument.value()] == 0xFFU) {
            valid = false;
            break;
          }
          op.has_argument = true;
          op.read_col_slot = reg_to_col[step->first_argument.value()];
        } else if (bkind != BuiltinAggregateKind::kCount) {
          valid = false;
          break;
        }
        plan.aggs[plan.agg_count++] = op;
        ++pos;
        continue;
      }
      valid = false;
      break;
    }

    if (valid && plan.pred_count > 0U && plan.agg_count > 0U) {
      out.kind = FastKernelKind::kFastFilteredScanAgg;
      out.entry_pc = plan.loop_pc;
      out.filtered_scan_agg = plan;
      return true;
    }
  }
  return false;
}

// ============================================================================
// Analyzer 2: Automatic-Index Hash Join Aggregate (kFastHashJoinAgg)
// ============================================================================
[[nodiscard]] bool TryAnalyzeHashJoinAgg(const BytecodeProgram& program,
                                         std::span<const RuntimeAggregate> aggregates,
                                         VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 20U || program.relations().size() != 1U ||
      !program.write_cursors().empty() || !program.sorters().empty() ||
      !program.windows().empty() || aggregates.empty()) {
    return false;
  }
  const OrderingRecordDescriptor& rdesc = program.relation(RelationId{0});
  if (rdesc.relation_purpose != RelationPurpose::kLookup || rdesc.key_columns.empty() ||
      program.symbol(rdesc.key_columns[0].collation) != BinaryCollation().name()) {
    return false;
  }

  for (std::size_t check_pc = 0U; check_pc + 12U < insns.size(); ++check_pc) {
    const auto* chk = std::get_if<CheckRelationLookupInstruction>(&insns[check_pc]);
    if (chk == nullptr || chk->relation.value() != 0U) {
      continue;
    }
    const std::size_t probe_pc = chk->ready_target.value();
    const std::size_t outer_next_pc = chk->empty_target.value();
    if (probe_pc <= check_pc + 6U || outer_next_pc <= probe_pc + 5U ||
        outer_next_pc >= insns.size()) {
      continue;
    }
    const auto* outer_next = std::get_if<NextInstruction>(&insns[outer_next_pc]);
    if (outer_next == nullptr || outer_next->next_target.value() != check_pc ||
        program.cursor(outer_next->cursor).storage != CursorStorageKind::kRowIdTable) {
      continue;
    }
    const CursorId outer_cursor = outer_next->cursor;

    // Validate build block: check_pc+1 .. probe_pc-1
    const auto* open_b = std::get_if<OpenReadCursorInstruction>(&insns[check_pc + 1U]);
    const auto* rew_b = std::get_if<RewindInstruction>(&insns[check_pc + 2U]);
    if (open_b == nullptr || rew_b == nullptr || open_b->cursor != rew_b->cursor ||
        open_b->cursor == outer_cursor ||
        program.cursor(open_b->cursor).storage != CursorStorageKind::kRowIdTable) {
      continue;
    }
    const CursorId build_cursor = open_b->cursor;
    std::size_t bpos = check_pc + 3U;
    std::array<FastReadColumn, 8> build_cols{};
    std::uint32_t build_col_count = 0U;
    std::uint32_t build_first_reg = 0U;
    bool build_ok = true;
    while (bpos < probe_pc) {
      RegisterId r{0};
      if (const auto src = TryDecodeReadSource(program, build_cursor, insns[bpos], r);
          src.has_value()) {
        if (build_col_count == 0U) {
          build_first_reg = r.value();
        } else if (r.value() != build_first_reg + build_col_count) {
          build_ok = false;
          break;
        }
        if (build_col_count >= build_cols.size()) {
          build_ok = false;
          break;
        }
        build_cols[build_col_count++] = *src;
        ++bpos;
        continue;
      }
      break;
    }
    if (!build_ok || build_col_count < 2U || bpos + 4U >= probe_pc) {
      continue;
    }
    const auto* ins_rel = std::get_if<InsertRelationInstruction>(&insns[bpos]);
    const auto* nxt_b = std::get_if<NextInstruction>(&insns[bpos + 1U]);
    const auto* cls_b = std::get_if<CloseCursorInstruction>(&insns[bpos + 2U]);
    const auto* seal_r = std::get_if<SealRelationInstruction>(&insns[bpos + 3U]);
    const auto* jmp_chk = std::get_if<JumpInstruction>(&insns[bpos + 4U]);
    if (ins_rel == nullptr || nxt_b == nullptr || cls_b == nullptr || seal_r == nullptr ||
        jmp_chk == nullptr || ins_rel->relation.value() != 0U ||
        ins_rel->first_value.value() != build_first_reg ||
        ins_rel->value_count != build_col_count || nxt_b->cursor != build_cursor ||
        nxt_b->next_target.value() != check_pc + 3U || cls_b->cursor != build_cursor ||
        rew_b->empty_target.value() != bpos + 2U || seal_r->relation.value() != 0U ||
        jmp_chk->target.value() != check_pc || bpos + 5U != probe_pc) {
      continue;
    }

    // Validate probe block: probe_pc .. outer_next_pc-1
    std::size_t ppos = probe_pc;
    RegisterId outer_key_reg{0};
    const auto outer_key_col =
        TryDecodeReadSource(program, outer_cursor, insns[ppos], outer_key_reg);
    if (!outer_key_col.has_value()) {
      continue;
    }
    ++ppos;
    if (ppos >= outer_next_pc) {
      continue;
    }
    const auto* jnull = std::get_if<JumpIfInstruction>(&insns[ppos]);
    if (jnull == nullptr || jnull->condition != JumpCondition::kIfNull ||
        jnull->input != outer_key_reg || jnull->target.value() != outer_next_pc) {
      continue;
    }
    ++ppos;
    RegisterId probe_key_reg = outer_key_reg;
    if (ppos < outer_next_pc) {
      if (const auto* cp = std::get_if<CopyInstruction>(&insns[ppos]);
          cp != nullptr && cp->input == outer_key_reg) {
        probe_key_reg = cp->output;
        ++ppos;
      }
    }
    TypeAffinity key_affinity = TypeAffinity::kNone;
    if (ppos < outer_next_pc) {
      if (const auto* aff = std::get_if<ApplyAffinityInstruction>(&insns[ppos]); aff != nullptr) {
        if (aff->input != probe_key_reg ||
            (aff->affinity != TypeAffinity::kNone && aff->affinity != TypeAffinity::kInteger &&
             aff->affinity != TypeAffinity::kNumeric)) {
          continue;
        }
        probe_key_reg = aff->output;
        key_affinity = aff->affinity;
        ++ppos;
      }
    }
    if (ppos >= outer_next_pc) {
      continue;
    }
    const auto* seek_p = std::get_if<SeekRelationPrefixInstruction>(&insns[ppos]);
    if (seek_p == nullptr || seek_p->first_key != probe_key_reg || seek_p->key_count != 1U ||
        seek_p->missing_target.value() != outer_next_pc ||
        program.cursor(seek_p->cursor).storage != CursorStorageKind::kEphemeralIndex) {
      continue;
    }
    const CursorId view_cursor = seek_p->cursor;
    const std::size_t inner_pc = ppos + 1U;
    const auto* next_p = std::get_if<NextRelationPrefixInstruction>(&insns[outer_next_pc - 1U]);
    if (next_p == nullptr || next_p->cursor != view_cursor || next_p->first_key != probe_key_reg ||
        next_p->key_count != 1U || next_p->next_target.value() != inner_pc) {
      continue;
    }

    // Parse inner aggregate body: inner_pc .. outer_next_pc - 2
    struct JoinRegOrigin {
      enum class Kind : std::uint8_t { kNone = 0, kCol = 1, kBinary = 2 };
      Kind kind = Kind::kNone;
      bool lhs_is_outer = false;
      bool rhs_is_outer = false;
      BinaryOperation op = BinaryOperation::kAdd;
      FastReadColumn lhs_col{};
      FastReadColumn rhs_col{};
    };
    constexpr std::size_t kMaxRegs = 64U;
    std::array<JoinRegOrigin, kMaxRegs> origins{};

    FastHashJoinAggPlan plan{};
    plan.outer_cursor = outer_cursor;
    plan.build_cursor = build_cursor;
    plan.view_cursor = view_cursor;
    plan.relation = RelationId{0};
    plan.check_pc = static_cast<std::uint32_t>(check_pc);
    plan.outer_next_pc = static_cast<std::uint32_t>(outer_next_pc);
    plan.build_key_col = build_cols[0];
    plan.outer_key_col = *outer_key_col;
    plan.key_affinity = key_affinity;

    bool body_ok = true;
    for (std::size_t k = inner_pc; k + 1U < outer_next_pc; ++k) {
      RegisterId out_reg{0};
      if (const auto src = TryDecodeReadSource(program, outer_cursor, insns[k], out_reg);
          src.has_value()) {
        if (out_reg == probe_key_reg || out_reg.value() >= kMaxRegs) {
          body_ok = false;
          break;
        }
        origins[out_reg.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::kCol,
            .lhs_is_outer = true,
            .lhs_col = *src,
        };
        continue;
      }
      if (const auto* rf = std::get_if<ReadFieldInstruction>(&insns[k]);
          rf != nullptr && rf->cursor == view_cursor && !rf->missing_value_affinity.has_value()) {
        if (rf->output == probe_key_reg || rf->output.value() >= kMaxRegs) {
          body_ok = false;
          break;
        }
        const ReadCursorDescriptor& vdesc = program.cursor(view_cursor);
        if (rf->field.value() >= vdesc.fields.size()) {
          body_ok = false;
          break;
        }
        const CursorFieldSource& vsrc = vdesc.fields[rf->field.value()];
        if (vsrc.kind != CursorFieldSourceKind::kRecordField ||
            vsrc.record_field >= build_col_count) {
          body_ok = false;
          break;
        }
        const std::uint32_t bf = vsrc.record_field;
        if (bf != 0U) {
          if (!plan.has_build_payload_col) {
            plan.has_build_payload_col = true;
            plan.build_payload_col = build_cols[bf];
            plan.build_payload_view_field = bf;
          } else if (plan.build_payload_view_field != bf) {
            body_ok = false;
            break;
          }
        }
        origins[rf->output.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::kCol,
            .lhs_is_outer = false,
            .lhs_col = build_cols[bf],
        };
        continue;
      }
      if (const auto* bin = std::get_if<BinaryInstruction>(&insns[k]); bin != nullptr) {
        if (!IsSupportedIntBinaryOp(bin->operation) || bin->output == probe_key_reg ||
            bin->output.value() >= kMaxRegs || bin->left.value() >= kMaxRegs ||
            bin->right.value() >= kMaxRegs) {
          body_ok = false;
          break;
        }
        const JoinRegOrigin& lo = origins[bin->left.value()];
        const JoinRegOrigin& ro = origins[bin->right.value()];
        if (lo.kind != JoinRegOrigin::Kind::kCol || ro.kind != JoinRegOrigin::Kind::kCol) {
          body_ok = false;
          break;
        }
        origins[bin->output.value()] = JoinRegOrigin{
            .kind = JoinRegOrigin::Kind::kBinary,
            .lhs_is_outer = lo.lhs_is_outer,
            .rhs_is_outer = ro.lhs_is_outer,
            .op = bin->operation,
            .lhs_col = lo.lhs_col,
            .rhs_col = ro.lhs_col,
        };
        continue;
      }
      if (const auto* sa = std::get_if<StepAggregateInstruction>(&insns[k]); sa != nullptr) {
        if (sa->effect_output.has_value() || plan.agg_count >= kMaxFastAggregates) {
          body_ok = false;
          break;
        }
        const std::uint32_t agg_idx = sa->aggregate.value();
        const AggregateDescriptor& adesc = program.aggregate(sa->aggregate);
        const BuiltinAggregateKind bkind = aggregates[agg_idx].function->builtin_kind();
        if (!IsFastBuiltinAggregate(bkind) || adesc.argument_count > 1U) {
          body_ok = false;
          break;
        }
        JoinAggTerm term{};
        term.aggregate_index = agg_idx;
        term.kind = bkind;
        if (adesc.argument_count == 1U) {
          if (sa->first_argument.value() >= kMaxRegs) {
            body_ok = false;
            break;
          }
          const JoinRegOrigin& ao = origins[sa->first_argument.value()];
          if (ao.kind == JoinRegOrigin::Kind::kNone) {
            body_ok = false;
            break;
          }
          term.has_argument = true;
          term.is_binary = (ao.kind == JoinRegOrigin::Kind::kBinary);
          term.binary_op = ao.op;
          term.lhs_is_outer = ao.lhs_is_outer;
          term.rhs_is_outer = ao.rhs_is_outer;
          term.lhs_col = ao.lhs_col;
          term.rhs_col = ao.rhs_col;
        } else if (bkind != BuiltinAggregateKind::kCount) {
          body_ok = false;
          break;
        }
        plan.aggs[plan.agg_count++] = term;
        continue;
      }
      body_ok = false;
      break;
    }

    if (body_ok && plan.agg_count > 0U) {
      out.kind = FastKernelKind::kFastHashJoinAgg;
      out.entry_pc = plan.check_pc;
      out.hash_join_agg = plan;
      return true;
    }
  }
  return false;
}

// ============================================================================
// Analyzer 3: Leaf-Batch Single-Window Query (kFastWindowQuery)
// ============================================================================
[[nodiscard]] bool TryAnalyzeFastWindowQuery(const BytecodeProgram& program,
                                             std::span<const RuntimeWindow> windows,
                                             VmFastKernelPlan& out) noexcept {
  const std::span<const Instruction> insns = program.instructions();
  if (insns.data() == nullptr || insns.size() < 16U || program.windows().size() != 1U ||
      !program.write_cursors().empty() || !program.sorters().empty() ||
      !program.aggregates().empty() || windows.empty()) {
    return false;
  }
  const WindowDescriptor& wdesc = program.window(WindowId{0});
  if (wdesc.invocations.size() != 1U || wdesc.bound_count != 0U || wdesc.passthrough_count > 2U ||
      wdesc.input_field_count == 0U || wdesc.input_field_count > kMaxFastReadCols) {
    return false;
  }
  const WindowInvocationDescriptor& inv = wdesc.invocations[0];
  const RuntimeWindowInvocation& inv_rt = windows[0].invocations[0];
  if (inv.partition_by.size() > 1U || inv.order_by.size() != 1U || inv.filter_field.has_value() ||
      inv.exclude != BytecodeWindowFrameExclude::kNoOthers) {
    return false;
  }
  if (inv.partition_by.size() == 1U &&
      (inv.partition_by[0].null_placement != BytecodeNullPlacement::kFirst ||
       inv_rt.partition_collations[0]->name() != BinaryCollation().name())) {
    return false;
  }
  if (inv.order_by[0].null_placement != BytecodeNullPlacement::kFirst ||
      inv_rt.order_collations[0]->name() != BinaryCollation().name()) {
    return false;
  }
  BuiltinAggregateKind agg_kind = BuiltinAggregateKind::kOther;
  bool has_agg_arg = false;
  std::uint8_t agg_arg_col = 0U;
  if (inv.kind == BytecodeWindowFunctionKind::kAggregate) {
    if (inv_rt.aggregate_function == nullptr) {
      return false;
    }
    agg_kind = inv_rt.aggregate_function->builtin_kind();
    if (agg_kind != BuiltinAggregateKind::kSum && agg_kind != BuiltinAggregateKind::kTotal &&
        agg_kind != BuiltinAggregateKind::kCount) {
      return false;
    }
    if (inv.start_kind != BytecodeWindowFrameBoundKind::kUnboundedPreceding ||
        (inv.end_kind != BytecodeWindowFrameBoundKind::kCurrentRow &&
         inv.end_kind != BytecodeWindowFrameBoundKind::kUnboundedFollowing) ||
        inv.argument_fields.size() > 1U) {
      return false;
    }
    if (inv.argument_fields.size() == 1U) {
      has_agg_arg = true;
      agg_arg_col = static_cast<std::uint8_t>(inv.argument_fields[0]);
    }
  } else if (inv.kind != BytecodeWindowFunctionKind::kRowNumber &&
             inv.kind != BytecodeWindowFunctionKind::kRank &&
             inv.kind != BytecodeWindowFunctionKind::kDenseRank) {
    return false;
  }

  // Locate EvaluateWindowInstruction.
  const EvaluateWindowInstruction* ev_ptr = nullptr;
  std::size_t eval_pc = insns.size();
  for (std::size_t i = 0U; i < insns.size(); ++i) {
    if (const auto* e = std::get_if<EvaluateWindowInstruction>(&insns[i]); e != nullptr) {
      ev_ptr = e;
      eval_pc = i;
      break;
    }
  }
  if (ev_ptr == nullptr || eval_pc < 8U) {
    return false;
  }
  const EvaluateWindowInstruction& ev = *ev_ptr;
  if (ev.window.value() != 0U || ev.bound_count != 0U) {
    return false;
  }

  // Walk backwards over: SealRelation(in) <- [Jump] <- CloseCursor(tbl) <- Next(tbl) <-
  // InsertRelation(in) <- ReadField* <- Rewind(tbl) <- OpenReadCursor(tbl).
  std::size_t p = eval_pc;
  const auto* seal_in = std::get_if<SealRelationInstruction>(&insns[--p]);
  if (seal_in == nullptr || seal_in->relation != ev.input_relation) {
    return false;
  }
  if (p == 0U) {
    return false;
  }
  if (const auto* jmp = std::get_if<JumpInstruction>(&insns[p - 1U]);
      jmp != nullptr && jmp->target.value() == p) {
    --p;
  }
  if (p < 5U) {
    return false;
  }
  const auto* cls_tbl = std::get_if<CloseCursorInstruction>(&insns[--p]);
  const auto* nxt_tbl = std::get_if<NextInstruction>(&insns[--p]);
  const auto* ins_in = std::get_if<InsertRelationInstruction>(&insns[--p]);
  if (cls_tbl == nullptr || nxt_tbl == nullptr || ins_in == nullptr ||
      cls_tbl->cursor != nxt_tbl->cursor || ins_in->relation != ev.input_relation ||
      ins_in->value_count != wdesc.input_field_count ||
      program.cursor(cls_tbl->cursor).storage != CursorStorageKind::kRowIdTable) {
    return false;
  }
  const CursorId tbl_cursor = cls_tbl->cursor;
  const std::size_t read_start_pc = nxt_tbl->next_target.value();
  if (read_start_pc < 2U || read_start_pc + wdesc.input_field_count != p) {
    return false;
  }
  const auto* open_tbl = std::get_if<OpenReadCursorInstruction>(&insns[read_start_pc - 2U]);
  const auto* rew_tbl = std::get_if<RewindInstruction>(&insns[read_start_pc - 1U]);
  if (open_tbl == nullptr || rew_tbl == nullptr || open_tbl->cursor != tbl_cursor ||
      rew_tbl->cursor != tbl_cursor) {
    return false;
  }
  std::array<FastReadColumn, kMaxFastReadCols> in_cols{};
  for (std::uint32_t c = 0U; c < wdesc.input_field_count; ++c) {
    RegisterId r{0};
    const auto src = TryDecodeReadSource(program, tbl_cursor, insns[read_start_pc + c], r);
    if (!src.has_value() || r.value() != ins_in->first_value.value() + c) {
      return false;
    }
    in_cols[c] = *src;
  }

  // Walk forward from eval_pc + 1:
  // CloseRelation(in) -> SealRelation(out) -> OpenReadCursor(out_cur) -> Rewind(out_cur) ->
  // ReadField(out_cur)* -> ResultRow -> [optional LIMIT] -> Next(out_cur) -> Halt.
  std::size_t f = eval_pc + 1U;
  if (f + 6U >= insns.size()) {
    return false;
  }
  const auto* cls_in = std::get_if<CloseRelationInstruction>(&insns[f]);
  const auto* seal_out = std::get_if<SealRelationInstruction>(&insns[f + 1U]);
  const auto* open_out = std::get_if<OpenReadCursorInstruction>(&insns[f + 2U]);
  const auto* rew_out = std::get_if<RewindInstruction>(&insns[f + 3U]);
  if (cls_in == nullptr || seal_out == nullptr || open_out == nullptr || rew_out == nullptr ||
      cls_in->relation != ev.input_relation || seal_out->relation != ev.output_relation ||
      open_out->cursor != rew_out->cursor) {
    return false;
  }
  const CursorId out_cursor = open_out->cursor;
  const ReadCursorDescriptor& odesc = program.cursor(out_cursor);
  if (odesc.storage != CursorStorageKind::kEphemeralTable &&
      odesc.storage != CursorStorageKind::kEphemeralIndex) {
    return false;
  }
  f += 4U;
  const std::size_t out_loop_pc = f;
  std::array<std::uint8_t, 3> out_src_fields{};
  std::uint8_t out_cnt = 0U;
  std::uint32_t res_first = 0U;
  while (f < insns.size()) {
    const auto* rf = std::get_if<ReadFieldInstruction>(&insns[f]);
    if (rf == nullptr || rf->cursor != out_cursor || rf->missing_value_affinity.has_value()) {
      break;
    }
    if (rf->field.value() >= odesc.fields.size() || out_cnt >= out_src_fields.size()) {
      return false;
    }
    const CursorFieldSource& osrc = odesc.fields[rf->field.value()];
    if (osrc.kind != CursorFieldSourceKind::kRecordField || osrc.record_field == 0U ||
        osrc.record_field > wdesc.passthrough_count + 1U) {
      return false;
    }
    if (out_cnt == 0U) {
      res_first = rf->output.value();
    } else if (rf->output.value() != res_first + out_cnt) {
      return false;
    }
    // Materialized output record has hidden seq at field 0, passthrough at 1..P, win_res at P+1.
    out_src_fields[out_cnt++] = static_cast<std::uint8_t>(osrc.record_field - 1U);
    ++f;
  }
  if (out_cnt == 0U || f + 1U >= insns.size()) {
    return false;
  }
  const auto* rr = std::get_if<ResultRowInstruction>(&insns[f]);
  if (rr == nullptr || rr->first.value() != res_first || rr->count != out_cnt) {
    return false;
  }
  ++f;

  bool has_limit = false;
  RegisterId limit_reg{0};
  RegisterId limit_one_reg{0};
  RegisterId unlimited_reg{0};
  if (f + 3U < insns.size()) {
    const auto* j_unlim = std::get_if<JumpIfInstruction>(&insns[f]);
    const auto* dec = std::get_if<BinaryInstruction>(&insns[f + 1U]);
    const auto* j_done = std::get_if<JumpIfInstruction>(&insns[f + 2U]);
    const auto* nxt_out = std::get_if<NextInstruction>(&insns[f + 3U]);
    if (j_unlim != nullptr && dec != nullptr && j_done != nullptr && nxt_out != nullptr &&
        j_unlim->condition == JumpCondition::kIfTrue && j_unlim->target.value() == f + 3U &&
        dec->operation == BinaryOperation::kSubtract && dec->output == dec->left &&
        j_done->condition == JumpCondition::kIfFalse && j_done->input == dec->output &&
        j_done->target.value() < insns.size() &&
        std::holds_alternative<HaltInstruction>(insns[j_done->target.value()]) &&
        nxt_out->cursor == out_cursor && nxt_out->next_target.value() == out_loop_pc) {
      has_limit = true;
      unlimited_reg = j_unlim->input;
      limit_reg = dec->left;
      limit_one_reg = dec->right;
      f += 3U;
    }
  }
  if (f + 1U >= insns.size()) {
    return false;
  }
  const auto* nxt_out = std::get_if<NextInstruction>(&insns[f]);
  const auto* halt_out = std::get_if<HaltInstruction>(&insns[f + 1U]);
  if (nxt_out == nullptr || halt_out == nullptr || nxt_out->cursor != out_cursor ||
      nxt_out->next_target.value() != out_loop_pc || rew_out->empty_target.value() != f + 1U) {
    return false;
  }

  FastWindowQueryPlan plan{};
  plan.table_cursor = tbl_cursor;
  plan.input_relation = ev.input_relation;
  plan.output_relation = ev.output_relation;
  plan.window = ev.window;
  plan.open_tbl_pc = static_cast<std::uint32_t>(read_start_pc - 2U);
  plan.halt_pc = static_cast<std::uint32_t>(f + 1U);
  plan.result_first = res_first;
  plan.output_count = out_cnt;
  plan.input_col_count = static_cast<std::uint8_t>(wdesc.input_field_count);
  plan.input_cols = in_cols;
  plan.passthrough_count = static_cast<std::uint8_t>(wdesc.passthrough_count);
  plan.out_src_fields = out_src_fields;
  plan.has_partition = !inv.partition_by.empty();
  if (plan.has_partition) {
    plan.partition_input_col = static_cast<std::uint8_t>(inv.partition_by[0].field_index);
    plan.partition_desc = inv.partition_by[0].order == BytecodeSortOrder::kDescending;
  }
  plan.order_input_col = static_cast<std::uint8_t>(inv.order_by[0].field_index);
  plan.order_desc = inv.order_by[0].order == BytecodeSortOrder::kDescending;
  plan.win_kind = inv.kind;
  plan.agg_kind = agg_kind;
  plan.has_agg_arg = has_agg_arg;
  plan.agg_arg_input_col = agg_arg_col;
  plan.frame_units = inv.frame_units;
  plan.end_kind = inv.end_kind;
  plan.has_limit = has_limit;
  plan.limit_reg = limit_reg;
  plan.limit_one_reg = limit_one_reg;
  plan.unlimited_reg = unlimited_reg;

  out.kind = FastKernelKind::kFastWindowQuery;
  out.entry_pc = plan.open_tbl_pc;
  out.window_query = plan;
  return true;
}

}  // namespace

bool Vm::Impl::TryAnalyzeJoinFilterWindowKernels() noexcept {
  if (TryAnalyzeHashJoinAgg(*program_, aggregates_, fast_kernels_)) {
    return true;
  }
  if (TryAnalyzeFastWindowQuery(*program_, windows_, fast_kernels_)) {
    return true;
  }
  return TryAnalyzeFilteredScanAgg(*program_, aggregates_, fast_kernels_);
}

Result<Vm::Impl::FastKernelOutcome> Vm::Impl::TryRunJoinFilterWindowKernel(
    std::uint64_t& step_instruction_count) {
  const bool allow_format4 = record_options_.schema_format >= RecordSchemaFormat::kFour;

  switch (fast_kernels_.kind) {
    // ========================================================================
    // Executor 1: Filtered / LIKE Global Scan Aggregate
    // ========================================================================
    case FastKernelKind::kFastFilteredScanAgg: {
      const FastFilteredScanAggPlan& plan = fast_kernels_.filtered_scan_agg;
      RuntimeCursor& rt = cursors_[plan.cursor.value()];
      if (rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }

      std::array<FastAggregateAccum, kMaxFastAggregates> accs{};
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
        if (!agg_rt.state.has_value() ||
            !agg_rt.function->TryReadFastAccum(*agg_rt.state, accs[a])) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
        }
      }
      const auto commit_aggs = [&]() noexcept {
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
          (void)agg_rt.function->TryCommitFastAccum(*agg_rt.state, accs[a]);
        }
      };

      std::array<CompiledLikePred, kMaxFastFilterPreds> like_preds{};
      for (std::uint8_t p = 0U; p < plan.pred_count; ++p) {
        if (plan.preds[p].kind == FastFilterPred::Kind::kTextLike) {
          like_preds[p] = CompileLikePattern(
              SqlValueAccess::Text(program_->constant(plan.preds[p].pattern_const)).bytes());
        }
      }

      bool need_rowid = false;
      std::uint32_t need_record_mask = 0U;
      bool can_single_pass = true;
      std::array<std::uint8_t, 32> field_to_slot{};
      for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
        if (plan.read_cols[c].kind == FastReadSourceKind::kRowId) {
          need_rowid = true;
        } else if (plan.read_cols[c].record_field < 32U) {
          need_record_mask |= (1U << plan.read_cols[c].record_field);
          field_to_slot[plan.read_cols[c].record_field] = c;
        } else {
          can_single_pass = false;
        }
      }

      // Reusable scratch outside the per-row hot path (zero 320B memset per row).
      std::array<FastRecordScalar, kMaxFastReadCols> cols{};
      std::array<FastAggregateAccum, kMaxFastAggregates> trial{};

      const auto eval_row = [&](ByteView payload, std::int64_t rid, bool is_table,
                                bool& need_fallback) noexcept -> void {
        if (can_single_pass && need_record_mask != 0U) {
          if (!TryDecodeRecordFieldsFast(payload, need_record_mask, field_to_slot, cols.data(),
                                         allow_format4)) {
            need_fallback = true;
            return;
          }
          if (need_rowid) {
            if (!is_table) {
              need_fallback = true;
              return;
            }
            for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
              if (plan.read_cols[c].kind == FastReadSourceKind::kRowId) {
                cols[c].kind = FastRecordScalarKind::kInteger;
                cols[c].integer_value = rid;
              }
            }
          }
        } else {
          for (std::uint8_t c = 0U; c < plan.read_col_count; ++c) {
            cols[c] = ReadFastColumn(payload, rid, is_table, plan.read_cols[c], allow_format4);
          }
        }

        for (std::uint8_t p = 0U; p < plan.pred_count; ++p) {
          const FastFilterPred& pred = plan.preds[p];
          const FastRecordScalar& val = cols[pred.read_col_slot];
          if (val.kind == FastRecordScalarKind::kNull ||
              val.kind == FastRecordScalarKind::kMissing) {
            return;
          }
          if (pred.kind == FastFilterPred::Kind::kIntCompare) {
            if (val.kind != FastRecordScalarKind::kInteger) {
              need_fallback = true;
              return;
            }
            if (!EvalIntComparison(pred.comparison, val.integer_value, pred.int_const)) {
              return;
            }
          } else {
            if (val.kind != FastRecordScalarKind::kText) {
              need_fallback = true;
              return;
            }
            if (!EvalCompiledLike(like_preds[p], val.bytes_value)) {
              return;
            }
          }
        }

        // Row matched all predicates -> step only plan.agg_count accumulators.
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          trial[a] = accs[a];
          const FastGlobalAggOp& op = plan.aggs[a];
          if (!op.has_argument) {
            if (!StepFastIntAgg(op.kind, trial[a], 0, false)) {
              need_fallback = true;
              return;
            }
          } else {
            const FastRecordScalar& val = cols[op.read_col_slot];
            if (val.kind == FastRecordScalarKind::kNull ||
                val.kind == FastRecordScalarKind::kMissing) {
              (void)StepFastIntAgg(op.kind, trial[a], 0, true);
            } else if (val.kind == FastRecordScalarKind::kInteger) {
              if (!StepFastIntAgg(op.kind, trial[a], val.integer_value, false)) {
                need_fallback = true;
                return;
              }
            } else {
              need_fallback = true;
              return;
            }
          }
        }
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          accs[a] = trial[a];
        }
      };

      const auto run_cursor = [&](auto& cursor) -> Result<FastKernelOutcome> {
        using CursorT = std::decay_t<decltype(cursor)>;
        constexpr bool kIsTable = std::is_same_v<CursorT, TableBtreeCursor>;
        std::uint64_t rows_scanned = 0U;
        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!cursor.TryBorrowLeafBatch(batch)) {
            if constexpr (!kIsTable) {
              ByteView interior_payload{};
              if (cursor.TryBorrowLocalPayload(interior_payload)) {
                bool need_fb = false;
                eval_row(interior_payload, 0, false, need_fb);
                if (need_fb) {
                  commit_aggs();
                  rt.ClearRecordCache();
                  program_counter_ = plan.loop_pc;
                  return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
                }
                ++rows_scanned;
                auto adv = cursor.Next();
                if (!adv.has_value()) {
                  return std::unexpected(std::move(adv.error()));
                }
                if (!*adv) {
                  break;
                }
                continue;
              }
            }
            commit_aggs();
            rt.ClearRecordCache();
            program_counter_ = plan.loop_pc;
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            const bool decoded = batch.page->TryDecodeLeafLocalCell(
                idx, payload, (kIsTable && need_rowid) ? &rid : nullptr);
            if (!decoded) {
              cursor.CommitLeafIndex(idx);
              commit_aggs();
              rt.ClearRecordCache();
              program_counter_ = plan.loop_pc;
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            bool need_fb = false;
            eval_row(payload, rid, kIsTable, need_fb);
            if (need_fb) {
              cursor.CommitLeafIndex(idx);
              commit_aggs();
              rt.ClearRecordCache();
              program_counter_ = plan.loop_pc;
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
            }
            ++rows_scanned;
          }
          cursor.CommitLeafIndex(batch.cell_count - 1U);
          auto adv = cursor.Next();
          if (!adv.has_value()) {
            return std::unexpected(std::move(adv.error()));
          }
          if (!*adv) {
            break;
          }
        }
        commit_aggs();
        rt.ClearRecordCache();
        step_instruction_count += rows_scanned * 4U + 4U;
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kJumpToPc,
                                 .next_pc = plan.next_pc + 1U};
      };

      if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
        return run_cursor(*tbl);
      }
      if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
        return run_cursor(*idx);
      }
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
    }

    // ========================================================================
    // Executor 2: Automatic-Index L1-Resident Hash Join Aggregate
    // ========================================================================
    case FastKernelKind::kFastHashJoinAgg: {
      const FastHashJoinAggPlan& plan = fast_kernels_.hash_join_agg;
      if (database_ == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }
      RuntimeCursor& outer_rt = cursors_[plan.outer_cursor.value()];
      if (outer_rt.row_state != RuntimeCursor::RowState::Ordinary) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }
      auto* outer_tbl = std::get_if<TableBtreeCursor>(&outer_rt.storage);
      if (outer_tbl == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }

      std::array<FastAggregateAccum, kMaxFastAggregates> accs{};
      for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
        RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
        if (!agg_rt.state.has_value() ||
            !agg_rt.function->TryReadFastAccum(*agg_rt.state, accs[a])) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
        }
      }
      const auto commit_aggs = [&]() noexcept {
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          RuntimeAggregate& agg_rt = aggregates_[plan.aggs[a].aggregate_index];
          (void)agg_rt.function->TryCommitFastAccum(*agg_rt.state, accs[a]);
        }
      };

      struct BuildEntry {
        std::int64_t key = 0;
        std::int64_t payload = 0;
        std::uint32_t next = std::numeric_limits<std::uint32_t>::max();
        bool payload_null = false;
      };
      constexpr std::uint32_t kEmpty = std::numeric_limits<std::uint32_t>::max();
      std::vector<BuildEntry> entries;
      std::vector<std::uint32_t> heads;

      try {
        // 1. Scan build table via BtreeLeafBatch and populate flat L1-friendly hash table.
        const PageNumber build_root{program_->cursor(plan.build_cursor).root_page.value()};
        auto opened_build = TableBtreeCursor::Open(*database_, build_root);
        if (!opened_build.has_value()) {
          return std::unexpected(std::move(opened_build.error()));
        }
        auto bfirst = opened_build->First();
        if (!bfirst.has_value()) {
          return std::unexpected(std::move(bfirst.error()));
        }
        const bool build_need_rowid = plan.build_key_col.kind == FastReadSourceKind::kRowId ||
                                      (plan.has_build_payload_col &&
                                       plan.build_payload_col.kind == FastReadSourceKind::kRowId);
        if (*bfirst) {
          while (true) {
            if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
              return std::unexpected(
                  VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
            }
            BtreeLeafBatch batch{};
            if (!opened_build->TryBorrowLeafBatch(batch)) {
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            if (entries.size() + (batch.cell_count - batch.current_index) >
                kMaxFastHashJoinBuildRows) {
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
              ByteView payload{};
              std::int64_t rid = 0;
              if (!batch.page->TryDecodeLeafLocalCell(idx, payload,
                                                      build_need_rowid ? &rid : nullptr)) {
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                         .disable_fast_entry = true};
              }
              const FastRecordScalar k =
                  ReadFastColumn(payload, rid, true, plan.build_key_col, allow_format4);
              if (k.kind == FastRecordScalarKind::kNull ||
                  k.kind == FastRecordScalarKind::kMissing) {
                continue;
              }
              if (k.kind != FastRecordScalarKind::kInteger) {
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                         .disable_fast_entry = true};
              }
              std::int64_t pv = 0;
              bool pnull = false;
              if (plan.has_build_payload_col) {
                const FastRecordScalar pcol =
                    ReadFastColumn(payload, rid, true, plan.build_payload_col, allow_format4);
                if (pcol.kind == FastRecordScalarKind::kNull ||
                    pcol.kind == FastRecordScalarKind::kMissing) {
                  pnull = true;
                } else if (pcol.kind == FastRecordScalarKind::kInteger) {
                  pv = pcol.integer_value;
                } else {
                  return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                           .disable_fast_entry = true};
                }
              }
              entries.push_back(BuildEntry{
                  .key = k.integer_value,
                  .payload = pv,
                  .next = kEmpty,
                  .payload_null = pnull,
              });
            }
            opened_build->CommitLeafIndex(batch.cell_count - 1U);
            auto bnext = opened_build->Next();
            if (!bnext.has_value()) {
              return std::unexpected(std::move(bnext.error()));
            }
            if (!*bnext) {
              break;
            }
          }
        }
        if (entries.empty()) {
          step_instruction_count += 16U;
          outer_rt.ClearRecordCache();
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kJumpToPc,
                                   .next_pc = plan.outer_next_pc + 1U};
        }

        std::size_t cap = 64U;
        while (cap < entries.size() * 2U) {
          cap <<= 1U;
        }
        heads.assign(cap, kEmpty);
        const std::size_t mask = cap - 1U;
        for (std::size_t i = entries.size(); i-- > 0U;) {
          const std::size_t bucket = static_cast<std::size_t>(MixHash64(entries[i].key)) & mask;
          entries[i].next = heads[bucket];
          heads[bucket] = static_cast<std::uint32_t>(i);
        }

        // 2. Stream outer table via BtreeLeafBatch and probe L1 hash table directly.
        bool outer_need_rowid = plan.outer_key_col.kind == FastReadSourceKind::kRowId;
        for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
          const JoinAggTerm& t = plan.aggs[a];
          if (t.has_argument && t.lhs_is_outer && t.lhs_col.kind == FastReadSourceKind::kRowId) {
            outer_need_rowid = true;
          }
          if (t.has_argument && t.is_binary && t.rhs_is_outer &&
              t.rhs_col.kind == FastReadSourceKind::kRowId) {
            outer_need_rowid = true;
          }
        }

        std::uint64_t outer_rows = 0U;
        std::uint64_t match_rows = 0U;
        const BuildEntry* const ent_data = entries.data();
        const std::uint32_t* const head_data = heads.data();

        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!outer_tbl->TryBorrowLeafBatch(batch)) {
            commit_aggs();
            outer_rt.ClearRecordCache();
            program_counter_ = plan.check_pc;
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                     .disable_fast_entry = true};
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView opayload{};
            std::int64_t orid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, opayload,
                                                    outer_need_rowid ? &orid : nullptr)) {
              outer_tbl->CommitLeafIndex(idx);
              commit_aggs();
              outer_rt.ClearRecordCache();
              program_counter_ = plan.check_pc;
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            const FastRecordScalar ok =
                ReadFastColumn(opayload, orid, true, plan.outer_key_col, allow_format4);
            if (ok.kind == FastRecordScalarKind::kNull ||
                ok.kind == FastRecordScalarKind::kMissing) {
              ++outer_rows;
              continue;
            }
            if (ok.kind != FastRecordScalarKind::kInteger) {
              outer_tbl->CommitLeafIndex(idx);
              commit_aggs();
              outer_rt.ClearRecordCache();
              program_counter_ = plan.check_pc;
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            ++outer_rows;
            const std::int64_t target_k = ok.integer_value;
            std::uint32_t bi = head_data[static_cast<std::size_t>(MixHash64(target_k)) & mask];
            if (bi == kEmpty) [[likely]] {
              continue;
            }
            std::array<FastAggregateAccum, kMaxFastAggregates> row_accs{};
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              row_accs[a] = accs[a];
            }
            bool row_fallback = false;
            std::uint64_t row_matches = 0U;
            for (; bi != kEmpty; bi = ent_data[bi].next) {
              const BuildEntry& be = ent_data[bi];
              if (be.key != target_k) {
                continue;
              }
              ++row_matches;
              for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
                const JoinAggTerm& term = plan.aggs[a];
                if (!term.has_argument) {
                  if (!StepFastIntAgg(term.kind, row_accs[a], 0, false)) {
                    row_fallback = true;
                    break;
                  }
                  continue;
                }
                struct JoinSideVal {
                  std::int64_t val = 0;
                  bool is_null = false;
                };
                const auto read_term_side = [&](bool is_outer, const FastReadColumn& col,
                                                JoinSideVal& out) noexcept -> bool {
                  if (is_outer) {
                    const FastRecordScalar s =
                        ReadFastColumn(opayload, orid, true, col, allow_format4);
                    if (s.kind == FastRecordScalarKind::kNull ||
                        s.kind == FastRecordScalarKind::kMissing) {
                      out = JoinSideVal{.val = 0, .is_null = true};
                      return true;
                    }
                    if (s.kind != FastRecordScalarKind::kInteger) {
                      return false;
                    }
                    out = JoinSideVal{.val = s.integer_value, .is_null = false};
                    return true;
                  }
                  if (col.kind == plan.build_key_col.kind &&
                      col.record_field == plan.build_key_col.record_field) {
                    out = JoinSideVal{.val = be.key, .is_null = false};
                    return true;
                  }
                  out = JoinSideVal{.val = be.payload, .is_null = be.payload_null};
                  return true;
                };
                JoinSideVal lhs{};
                if (!read_term_side(term.lhs_is_outer, term.lhs_col, lhs)) {
                  row_fallback = true;
                  break;
                }
                if (!term.is_binary) {
                  if (!StepFastIntAgg(term.kind, row_accs[a], lhs.val, lhs.is_null)) {
                    row_fallback = true;
                    break;
                  }
                } else {
                  JoinSideVal rhs{};
                  if (!read_term_side(term.rhs_is_outer, term.rhs_col, rhs)) {
                    row_fallback = true;
                    break;
                  }
                  if (lhs.is_null || rhs.is_null) {
                    (void)StepFastIntAgg(term.kind, row_accs[a], 0, true);
                  } else {
                    std::int64_t combined = 0;
                    if (!ApplyFastIntBinaryOp(term.binary_op, lhs.val, rhs.val, combined) ||
                        !StepFastIntAgg(term.kind, row_accs[a], combined, false)) {
                      row_fallback = true;
                      break;
                    }
                  }
                }
              }
              if (row_fallback) {
                break;
              }
            }
            if (row_fallback) {
              outer_tbl->CommitLeafIndex(idx);
              commit_aggs();
              outer_rt.ClearRecordCache();
              program_counter_ = plan.check_pc;
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            for (std::uint8_t a = 0U; a < plan.agg_count; ++a) {
              accs[a] = row_accs[a];
            }
            match_rows += row_matches;
          }
          outer_tbl->CommitLeafIndex(batch.cell_count - 1U);
          auto onext = outer_tbl->Next();
          if (!onext.has_value()) {
            return std::unexpected(std::move(onext.error()));
          }
          if (!*onext) {
            break;
          }
        }
        commit_aggs();
        outer_rt.ClearRecordCache();
        step_instruction_count +=
            static_cast<std::uint64_t>(entries.size()) * 4U + outer_rows * 4U + match_rows * 4U;
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kJumpToPc,
                                 .next_pc = plan.outer_next_pc + 1U};
      } catch (const std::bad_alloc&) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }
    }

    // ========================================================================
    // Executor 3: Leaf-Batch Single-Window Query (zero ephemeral relation I/O)
    // ========================================================================
    case FastKernelKind::kFastWindowQuery: {
      const FastWindowQueryPlan& plan = fast_kernels_.window_query;
      if (database_ == nullptr) {
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
      }

      std::size_t limit_count = std::numeric_limits<std::size_t>::max();
      if (plan.has_limit) {
        const SqlValue& unlim_val = registers_[plan.unlimited_reg.value()];
        const bool unlimited =
            unlim_val.type() == SqlValueType::kInteger && SqlValueAccess::Integer(unlim_val) != 0;
        if (!unlimited) {
          const SqlValue& lim_val = registers_[plan.limit_reg.value()];
          const SqlValue& one_val = registers_[plan.limit_one_reg.value()];
          if (lim_val.type() != SqlValueType::kInteger ||
              one_val.type() != SqlValueType::kInteger || SqlValueAccess::Integer(one_val) != 1) {
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
          }
          const std::int64_t lim = SqlValueAccess::Integer(lim_val);
          if (lim <= 0) {
            relations_[plan.input_relation.value()].reset();
            relations_[plan.output_relation.value()].reset();
            ClearExecution();
            state_ = VmState::kDone;
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kReturnStep,
                                     .step = VmStep::kDone};
          }
          limit_count = static_cast<std::size_t>(lim);
        }
      }

      struct CompactWinRow {
        std::int64_t ord = 0;
        std::int64_t val = 0;
        std::array<std::int64_t, 2> pass{};
        std::uint32_t part_id = 0U;
        std::uint8_t flags = 0U;  // bit0: pass0_null, bit1: pass1_null, bit2: val_null
      };
      struct PartInfo {
        std::uint64_t hash = 0U;
        std::int64_t key_int = 0;
        std::uint32_t text_off = 0U;
        std::uint32_t text_len = 0U;
        std::uint32_t count = 0U;
        std::int64_t last_ord = 0;
        bool ordered = true;
      };

      try {
        std::string text_arena;
        std::vector<CompactWinRow> rows;
        std::vector<PartInfo> parts;
        std::vector<std::uint32_t> part_buckets;
        constexpr std::uint32_t kEmptyPart = std::numeric_limits<std::uint32_t>::max();
        enum class PartType : std::uint8_t { kNone = 0, kText = 1, kInteger = 2 };
        PartType part_type = PartType::kNone;

        // Deduplicate input columns for single-pass record decoding.
        std::array<FastReadColumn, kMaxFastReadCols> uniq_cols{};
        std::array<std::uint8_t, kMaxFastReadCols> input_to_slot{};
        std::uint8_t uniq_count = 0U;
        bool need_rowid = false;
        std::uint32_t need_record_mask = 0U;
        bool can_single_pass = true;
        std::array<std::uint8_t, 32> field_to_slot{};
        for (std::uint8_t c = 0U; c < plan.input_col_count; ++c) {
          const std::uint8_t slot = FindOrAddReadCol(uniq_cols, uniq_count, plan.input_cols[c]);
          input_to_slot[c] = slot;
        }
        for (std::uint8_t s = 0U; s < uniq_count; ++s) {
          if (uniq_cols[s].kind == FastReadSourceKind::kRowId) {
            need_rowid = true;
          } else if (uniq_cols[s].record_field < 32U) {
            need_record_mask |= (1U << uniq_cols[s].record_field);
            field_to_slot[uniq_cols[s].record_field] = s;
          } else {
            can_single_pass = false;
          }
        }
        std::array<bool, 2> pass_used{};
        for (std::uint8_t p = 0U; p < plan.passthrough_count; ++p) {
          for (std::uint8_t oi = 0U; oi < plan.output_count; ++oi) {
            if (plan.out_src_fields[oi] == p) {
              pass_used[p] = true;
              break;
            }
          }
        }

        const PageNumber tbl_root{program_->cursor(plan.table_cursor).root_page.value()};
        auto opened = TableBtreeCursor::Open(*database_, tbl_root);
        if (!opened.has_value()) {
          return std::unexpected(std::move(opened.error()));
        }
        auto first = opened->First();
        if (!first.has_value()) {
          return std::unexpected(std::move(first.error()));
        }
        if (!*first) {
          relations_[plan.input_relation.value()].reset();
          relations_[plan.output_relation.value()].reset();
          ClearExecution();
          state_ = VmState::kDone;
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kReturnStep,
                                   .step = VmStep::kDone};
        }

        const auto rehash_parts = [&]() {
          const std::size_t new_cap = part_buckets.empty() ? 128U : (part_buckets.size() * 2U);
          part_buckets.assign(new_cap, kEmptyPart);
          const std::size_t mask = new_cap - 1U;
          for (std::uint32_t pid = 0U; pid < static_cast<std::uint32_t>(parts.size()); ++pid) {
            std::size_t slot = static_cast<std::size_t>(parts[pid].hash) & mask;
            while (part_buckets[slot] != kEmptyPart) {
              slot = (slot + 1U) & mask;
            }
            part_buckets[slot] = pid;
          }
        };

        if (plan.has_partition) {
          part_buckets.assign(128U, kEmptyPart);
        }

        std::array<FastRecordScalar, kMaxFastReadCols> cols{};
        bool single_ordered = true;
        std::int64_t single_last_ord = 0;
        const bool odesc = plan.order_desc;
        const std::uint8_t ord_slot = input_to_slot[plan.order_input_col];
        const std::uint8_t part_slot =
            plan.has_partition ? input_to_slot[plan.partition_input_col] : 0U;
        const std::uint8_t agg_slot = plan.has_agg_arg ? input_to_slot[plan.agg_arg_input_col] : 0U;

        while (true) {
          if (interrupt_flag_ != nullptr && interrupt_flag_->load(std::memory_order_relaxed)) {
            return std::unexpected(
                VmError(ErrorCode::kInterrupted, "VM execution was interrupted"));
          }
          BtreeLeafBatch batch{};
          if (!opened->TryBorrowLeafBatch(batch)) {
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                     .disable_fast_entry = true};
          }
          if (rows.size() + (batch.cell_count - batch.current_index) > kMaxFastWindowRows) {
            return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                     .disable_fast_entry = true};
          }
          for (std::size_t idx = batch.current_index; idx < batch.cell_count; ++idx) {
            ByteView payload{};
            std::int64_t rid = 0;
            if (!batch.page->TryDecodeLeafLocalCell(idx, payload, need_rowid ? &rid : nullptr)) {
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            if (can_single_pass && need_record_mask != 0U) {
              if (!TryDecodeRecordFieldsFast(payload, need_record_mask, field_to_slot, cols.data(),
                                             allow_format4)) {
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                         .disable_fast_entry = true};
              }
              if (need_rowid) {
                for (std::uint8_t s = 0U; s < uniq_count; ++s) {
                  if (uniq_cols[s].kind == FastReadSourceKind::kRowId) {
                    cols[s].kind = FastRecordScalarKind::kInteger;
                    cols[s].integer_value = rid;
                  }
                }
              }
            } else {
              for (std::uint8_t s = 0U; s < uniq_count; ++s) {
                cols[s] = ReadFastColumn(payload, rid, true, uniq_cols[s], allow_format4);
              }
            }

            CompactWinRow r{};
            const FastRecordScalar& oc = cols[ord_slot];
            if (oc.kind != FastRecordScalarKind::kInteger) {
              return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                       .disable_fast_entry = true};
            }
            r.ord = oc.integer_value;

            for (std::uint8_t p = 0U; p < plan.passthrough_count; ++p) {
              if (!pass_used[p]) {
                continue;
              }
              const FastRecordScalar& ps = cols[input_to_slot[p]];
              if (ps.kind == FastRecordScalarKind::kNull ||
                  ps.kind == FastRecordScalarKind::kMissing) {
                r.flags |= static_cast<std::uint8_t>(1U << p);
              } else if (ps.kind == FastRecordScalarKind::kInteger) {
                r.pass[p] = ps.integer_value;
              } else {
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                         .disable_fast_entry = true};
              }
            }

            if (plan.has_agg_arg) {
              const FastRecordScalar& ac = cols[agg_slot];
              if (ac.kind == FastRecordScalarKind::kNull ||
                  ac.kind == FastRecordScalarKind::kMissing) {
                r.flags |= 4U;
              } else if (ac.kind == FastRecordScalarKind::kInteger) {
                r.val = ac.integer_value;
              } else {
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                         .disable_fast_entry = true};
              }
            }

            if (plan.has_partition) {
              const FastRecordScalar& pc = cols[part_slot];
              std::uint32_t pid = kEmptyPart;
              if (pc.kind == FastRecordScalarKind::kText) {
                if (part_type == PartType::kNone) {
                  part_type = PartType::kText;
                } else if (part_type != PartType::kText) {
                  return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                           .disable_fast_entry = true};
                }
                const std::string_view sv{reinterpret_cast<const char*>(pc.bytes_value.data()),
                                          pc.bytes_value.size()};
                const std::uint64_t h = HashTextKey(sv);
                const std::size_t mask = part_buckets.size() - 1U;
                std::size_t slot = static_cast<std::size_t>(h) & mask;
                const char* const adata = text_arena.data();
                while (true) {
                  const std::uint32_t cur = part_buckets[slot];
                  if (cur == kEmptyPart) {
                    if (text_arena.size() > std::numeric_limits<std::uint32_t>::max() - sv.size()) {
                      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                               .disable_fast_entry = true};
                    }
                    pid = static_cast<std::uint32_t>(parts.size());
                    const auto off = static_cast<std::uint32_t>(text_arena.size());
                    text_arena.append(sv.data(), sv.size());
                    parts.push_back(PartInfo{
                        .hash = h,
                        .text_off = off,
                        .text_len = static_cast<std::uint32_t>(sv.size()),
                        .count = 0U,
                        .last_ord = r.ord,
                        .ordered = true,
                    });
                    part_buckets[slot] = pid;
                    if (parts.size() * 2U >= part_buckets.size()) {
                      rehash_parts();
                    }
                    break;
                  }
                  const PartInfo& pi = parts[cur];
                  if (pi.hash == h && pi.text_len == sv.size() &&
                      std::memcmp(adata + pi.text_off, sv.data(), sv.size()) == 0) {
                    pid = cur;
                    break;
                  }
                  slot = (slot + 1U) & mask;
                }
              } else if (pc.kind == FastRecordScalarKind::kInteger) {
                if (part_type == PartType::kNone) {
                  part_type = PartType::kInteger;
                } else if (part_type != PartType::kInteger) {
                  return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                           .disable_fast_entry = true};
                }
                const std::int64_t kv = pc.integer_value;
                const std::uint64_t h = MixHash64(kv);
                const std::size_t mask = part_buckets.size() - 1U;
                std::size_t slot = static_cast<std::size_t>(h) & mask;
                while (true) {
                  const std::uint32_t cur = part_buckets[slot];
                  if (cur == kEmptyPart) {
                    pid = static_cast<std::uint32_t>(parts.size());
                    parts.push_back(PartInfo{
                        .hash = h,
                        .key_int = kv,
                        .count = 0U,
                        .last_ord = r.ord,
                        .ordered = true,
                    });
                    part_buckets[slot] = pid;
                    if (parts.size() * 2U >= part_buckets.size()) {
                      rehash_parts();
                    }
                    break;
                  }
                  if (parts[cur].key_int == kv) {
                    pid = cur;
                    break;
                  }
                  slot = (slot + 1U) & mask;
                }
              } else {
                return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                         .disable_fast_entry = true};
              }
              r.part_id = pid;
              PartInfo& pi = parts[pid];
              if (pi.count > 0U && pi.ordered &&
                  (odesc ? (pi.last_ord < r.ord) : (pi.last_ord > r.ord))) {
                pi.ordered = false;
              }
              pi.last_ord = r.ord;
              ++pi.count;
            } else {
              if (!rows.empty() && single_ordered &&
                  (odesc ? (single_last_ord < r.ord) : (single_last_ord > r.ord))) {
                single_ordered = false;
              }
              single_last_ord = r.ord;
            }
            rows.push_back(r);
          }
          opened->CommitLeafIndex(batch.cell_count - 1U);
          auto next = opened->Next();
          if (!next.has_value()) {
            return std::unexpected(std::move(next.error()));
          }
          if (!*next) {
            break;
          }
        }

        const std::size_t total_rows = rows.size();
        const std::size_t emit_count = std::min(total_rows, limit_count);
        fast_stream_.Reset();
        fast_stream_.group_rows.reserve(emit_count);

        const auto push_out = [&](const CompactWinRow& r, FastGroupValue win_val) {
          FastGroupRow out_row{};
          for (std::uint8_t oi = 0U; oi < plan.output_count; ++oi) {
            const std::uint8_t src = plan.out_src_fields[oi];
            if (src < plan.passthrough_count) {
              out_row.values[oi] = ((r.flags & static_cast<std::uint8_t>(1U << src)) != 0U)
                                       ? FastGroupValue{.kind = FastGroupValue::Kind::kNull}
                                       : FastGroupValue{.kind = FastGroupValue::Kind::kInteger,
                                                        .integer = r.pass[src]};
            } else {
              out_row.values[oi] = win_val;
            }
          }
          fast_stream_.group_rows.push_back(out_row);
        };

        const auto eval_partition = [&](std::span<const CompactWinRow> part,
                                        std::size_t part_emit_count) -> Status {
          const std::size_t p_len = part.size();
          if (plan.win_kind == BytecodeWindowFunctionKind::kRowNumber) {
            for (std::size_t i = 0U; i < part_emit_count; ++i) {
              push_out(part[i], FastGroupValue{.kind = FastGroupValue::Kind::kInteger,
                                               .integer = static_cast<std::int64_t>(i + 1U)});
            }
          } else if (plan.win_kind == BytecodeWindowFunctionKind::kRank ||
                     plan.win_kind == BytecodeWindowFunctionKind::kDenseRank) {
            std::int64_t dense = 0;
            std::size_t g = 0U;
            while (g < part_emit_count) {
              std::size_t gend = g + 1U;
              while (gend < p_len && part[gend].ord == part[g].ord) {
                ++gend;
              }
              ++dense;
              const std::int64_t rval = plan.win_kind == BytecodeWindowFunctionKind::kRank
                                            ? static_cast<std::int64_t>(g + 1U)
                                            : dense;
              const std::size_t lim_g = std::min(gend, part_emit_count);
              for (std::size_t i = g; i < lim_g; ++i) {
                push_out(part[i],
                         FastGroupValue{.kind = FastGroupValue::Kind::kInteger, .integer = rval});
              }
              g = gend;
            }
          } else if (plan.end_kind == BytecodeWindowFrameBoundKind::kUnboundedFollowing) {
            std::int64_t acc = 0;
            double racc = 0.0;
            bool has_val = false;
            for (std::size_t i = 0U; i < p_len; ++i) {
              const bool is_null = (part[i].flags & 4U) != 0U;
              if (plan.agg_kind == BuiltinAggregateKind::kCount) {
                if (!plan.has_agg_arg || !is_null) {
                  ++acc;
                }
              } else if (!is_null) {
                has_val = true;
                if (plan.agg_kind == BuiltinAggregateKind::kTotal) {
                  racc += static_cast<double>(part[i].val);
                } else {
                  const std::int64_t iv = part[i].val;
                  if ((iv > 0 && acc > std::numeric_limits<std::int64_t>::max() - iv) ||
                      (iv < 0 && acc < std::numeric_limits<std::int64_t>::min() - iv)) {
                    return std::unexpected(Error::Create(ErrorCode::kGeneric, "integer overflow"));
                  }
                  acc += iv;
                }
              }
            }
            const FastGroupValue wv =
                plan.agg_kind == BuiltinAggregateKind::kCount
                    ? FastGroupValue{.kind = FastGroupValue::Kind::kInteger, .integer = acc}
                    : (plan.agg_kind == BuiltinAggregateKind::kTotal
                           ? FastGroupValue{.kind = FastGroupValue::Kind::kReal, .real = racc}
                           : (has_val ? FastGroupValue{.kind = FastGroupValue::Kind::kInteger,
                                                       .integer = acc}
                                      : FastGroupValue{.kind = FastGroupValue::Kind::kNull}));
            for (std::size_t i = 0U; i < part_emit_count; ++i) {
              push_out(part[i], wv);
            }
          } else {
            std::int64_t acc = 0;
            double racc = 0.0;
            bool has_val = false;
            const bool by_rows = (plan.frame_units == BytecodeWindowFrameUnits::kRows);
            std::size_t i = 0U;
            while (i < part_emit_count) {
              std::size_t gend = i + 1U;
              if (!by_rows) {
                while (gend < p_len && part[gend].ord == part[i].ord) {
                  ++gend;
                }
              }
              for (std::size_t k = i; k < gend; ++k) {
                const bool is_null = (part[k].flags & 4U) != 0U;
                if (plan.agg_kind == BuiltinAggregateKind::kCount) {
                  if (!plan.has_agg_arg || !is_null) {
                    ++acc;
                  }
                } else if (!is_null) {
                  has_val = true;
                  if (plan.agg_kind == BuiltinAggregateKind::kTotal) {
                    racc += static_cast<double>(part[k].val);
                  } else {
                    const std::int64_t iv = part[k].val;
                    if ((iv > 0 && acc > std::numeric_limits<std::int64_t>::max() - iv) ||
                        (iv < 0 && acc < std::numeric_limits<std::int64_t>::min() - iv)) {
                      return std::unexpected(
                          Error::Create(ErrorCode::kGeneric, "integer overflow"));
                    }
                    acc += iv;
                  }
                }
              }
              const FastGroupValue wv =
                  plan.agg_kind == BuiltinAggregateKind::kCount
                      ? FastGroupValue{.kind = FastGroupValue::Kind::kInteger, .integer = acc}
                      : (plan.agg_kind == BuiltinAggregateKind::kTotal
                             ? FastGroupValue{.kind = FastGroupValue::Kind::kReal, .real = racc}
                             : (has_val ? FastGroupValue{.kind = FastGroupValue::Kind::kInteger,
                                                         .integer = acc}
                                        : FastGroupValue{.kind = FastGroupValue::Kind::kNull}));
              const std::size_t lim_g = std::min(gend, part_emit_count);
              for (std::size_t k = i; k < lim_g; ++k) {
                push_out(part[k], wv);
              }
              i = gend;
            }
          }
          return {};
        };

        const auto ord_cmp = [odesc](const CompactWinRow& a, const CompactWinRow& b) noexcept {
          return odesc ? (a.ord > b.ord) : (a.ord < b.ord);
        };

        if (!plan.has_partition) {
          if (!single_ordered) {
            std::ranges::stable_sort(rows, ord_cmp);
          }
          if (auto st = eval_partition(rows, emit_count); !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
        } else {
          // Sort only the distinct partition keys, then scatter/evaluate ONLY needed partitions.
          std::vector<std::uint32_t> part_order(parts.size());
          for (std::uint32_t pid = 0U; pid < static_cast<std::uint32_t>(parts.size()); ++pid) {
            part_order[pid] = pid;
          }
          const bool pdesc = plan.partition_desc;
          if (part_type == PartType::kText) {
            const char* const adata = text_arena.data();
            std::ranges::sort(part_order, [&](std::uint32_t a, std::uint32_t b) noexcept {
              const std::string_view sa{adata + parts[a].text_off, parts[a].text_len};
              const std::string_view sb{adata + parts[b].text_off, parts[b].text_len};
              return pdesc ? (sa > sb) : (sa < sb);
            });
          } else {
            std::ranges::sort(part_order, [&](std::uint32_t a, std::uint32_t b) noexcept {
              return pdesc ? (parts[a].key_int > parts[b].key_int)
                           : (parts[a].key_int < parts[b].key_int);
            });
          }

          constexpr std::uint32_t kSkipPart = std::numeric_limits<std::uint32_t>::max();
          std::vector<std::uint32_t> write_pos(parts.size(), kSkipPart);
          struct ActivePart {
            std::uint32_t pid = 0U;
            std::uint32_t begin = 0U;
            std::uint32_t end = 0U;
          };
          std::vector<ActivePart> active_parts;
          std::uint32_t needed_rows = 0U;
          for (std::uint32_t pid : part_order) {
            if (needed_rows >= emit_count) {
              break;
            }
            const std::uint32_t cnt = parts[pid].count;
            write_pos[pid] = needed_rows;
            active_parts.push_back(ActivePart{
                .pid = pid,
                .begin = needed_rows,
                .end = needed_rows + cnt,
            });
            needed_rows += cnt;
          }

          std::vector<CompactWinRow> bucketed(needed_rows);
          for (const CompactWinRow& r : rows) {
            std::uint32_t& pos = write_pos[r.part_id];
            if (pos != kSkipPart) {
              bucketed[pos++] = r;
            }
          }

          for (const ActivePart& ap : active_parts) {
            if (!parts[ap.pid].ordered) {
              std::ranges::stable_sort(bucketed.begin() + static_cast<std::ptrdiff_t>(ap.begin),
                                       bucketed.begin() + static_cast<std::ptrdiff_t>(ap.end),
                                       ord_cmp);
            }
            const std::size_t part_emit_count =
                std::min<std::size_t>(ap.end, emit_count) - static_cast<std::size_t>(ap.begin);
            if (auto st = eval_partition(
                    std::span<const CompactWinRow>{bucketed}.subspan(ap.begin, ap.end - ap.begin),
                    part_emit_count);
                !st.has_value()) {
              return std::unexpected(std::move(st.error()));
            }
          }
        }

        relations_[plan.input_relation.value()].reset();
        relations_[plan.output_relation.value()].reset();
        step_instruction_count += static_cast<std::uint64_t>(total_rows) * 3U + 16U;
        fast_stream_.kind = FastStreamKind::kGroupRows;
        fast_stream_.index = 0U;
        fast_stream_.group_result_first = plan.result_first;
        fast_stream_.group_output_count = plan.output_count;
        auto first_step = TryStepFastStream();
        if (!first_step.has_value()) {
          return std::unexpected(std::move(first_step.error()));
        }
        if (!first_step->has_value()) {
          return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                   .disable_fast_entry = true};
        }
        return FastKernelOutcome{
            .kind = FastKernelOutcome::Kind::kReturnStep,
            .step = **first_step,
        };
      } catch (const std::bad_alloc&) {
        fast_stream_.Reset();
        return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback,
                                 .disable_fast_entry = true};
      }
    }

    default:
      return FastKernelOutcome{.kind = FastKernelOutcome::Kind::kFallback};
  }
}

}  // namespace modern_sqlite
