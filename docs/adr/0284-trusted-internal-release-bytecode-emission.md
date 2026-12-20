# ADR-0284: Trusted Internal Release Bytecode Emission for Single-Scope Reads

- **Status:** Accepted
- **Date:** 2026-12-20

## Context

In `WriteSession::State::CompileSelectFast`, every newly prepared read statement flows through `Parse -> Bind -> LogicalPlan -> PhysicalPlan -> PlanLowerer -> ProgramBuilder -> RecycledProgramStorage::BuildShared -> Vm::CreateReusing`.

Historically, `RecycledProgramStorage::BuildShared` unconditionally invoked `VerifyBuilderInput`, which executes `TryVerifySimpleReadBuilderFrontDoor` (full descriptor and UTF-8 column metadata re-validation) followed by `TryVerifyAndAnalyzeSingleScopeFast` (a ~1,500-line, ~40 KB CFG dataflow simulator over register, cursor, and capability state masks). Profiling on Clang 23 `-O3` and MSVC 14.52 `/O2` showed that re-verifying internal `PlanLowerer` output accounted for ~17% of lowering latency and pulled ~10 cold 4 KB code pages into the L1I/iTLB working set on every WAL-interleaved prepare.

At the same time, the VM (`Vm::Impl::Initialize`) consumes only two static artifacts produced during finalization:

1. `ProgramExecutionSummary` (`peek_single_row_cursor_mask`, `compare_collation_mask`, `compare_collation_overflow`, `has_scalar_calls`, `max_constant_bytes`, `has_max_constant_bytes`, `uses_extra_databases`, `instruction_summary_valid`), and
2. `ProgramVerificationMetrics::owned_bytes` (for statement memory accounting) plus `maximum_subroutine_depth` (`0` for single-scope reads) and `ProgramInput::requires_database_snapshot`.

All four instruction-level summary flags are trivial monotonic properties of the instructions appended through `ProgramBuilder`.

## Decision

Introduce an opt-in `ProgramVerificationMode` (`Full`, `TrustedInternalRelease`) defaulting to `Full`, gated by `TrustedInternalReleaseBypassCompiledIn()`:

- **Summary tracking in `ProgramBuilder`**: Track `peek_disqualified_mask_`, `compare_collation_mask_`, `compare_collation_overflow_`, and `has_scalar_calls_` directly during emission: compile-time `if constexpr` (`NoteSummaryForOp`) on the hot `TryAppendSimpleFast`/`TryAppendPatchedFast` paths (zero instructions for all non-summary opcodes) and a compact `switch` (`NoteSummaryForInstruction`) on the fallback `AppendInstruction`/`AppendPatched` paths.
- **Trusted internal Release finalization (`TryFinalizeTrustedSimpleRead`)**:
  - Enabled **only** when `RecycledProgramStorage::BuildShared` is called with `ProgramVerificationMode::TrustedInternalRelease` **and** `TrustedInternalReleaseBypassCompiledIn()` is `true` — i.e., `NDEBUG` is defined, `MODERN_SQLITE_ENABLE_INSTRUMENTATION` is disabled (`0` or undefined), and no sanitizer (`ASan`, `TSan`, `UBSan`, `MSan`) or libFuzzer macro (`FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION`) is active.
  - Restricted strictly to single-scope `Select` / `Read` / `TransactionScope` programs with `1..256` instructions, `<= 64` registers, `<= 32` `RowIdTable`/`Index` cursors, `<= 16` capability descriptors, zero `write_cursors`/`subroutines`/`coroutines`/`relations`/`hash_joins`/`hash_groups`/`windows`/`conflict_deletes`, valid UTF-8 result column names/declared types and valid affinities, and default-scale resource and analysis limits (`maximum_owned_bytes >= 1 MiB`, `maximum_analysis_words >= default`, `maximum_analysis_edge_words >= default`).
  - Always runs `ProgramBuilder::PrepareForBuild` (label binding and branch patching), computes retained `owned_bytes`, `max_constant_bytes`, `uses_extra_databases`, `peek_single_row_cursor_mask`, and `requires_database_snapshot`, and sets `instruction_summary_valid = true`.
  - Any program outside this strict subset (writes, subqueries/coroutines, CTE materialization, virtual tables, invalid UTF-8 column metadata, tightened custom limits, oversized constants/buffers) seamlessly falls back to full `VerifyBuilderInput`.
- **Internal caller boundary**: Only `WriteSession::State::CompileSelectFast` opts into `ProgramVerificationMode::TrustedInternalRelease` via `LowerPlanSharedReusing`.

## Invariants & Safety Guarantees

1. **Full verification in Debug, Instrumentation, Sanitizer, and Fuzzer builds**: Whenever `!defined(NDEBUG)`, `MODERN_SQLITE_ENABLE_INSTRUMENTATION != 0`, `MODERN_SQLITE_TSAN_ENABLED != 0`, `FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION`, or any ASan/TSan/UBSan/MSan macro is active, `TrustedInternalReleaseBypassCompiledIn()` evaluates to `false` and `TrustedInternalRelease` unconditionally runs full `VerifyBuilderInput`. Any `PlanLowerer` bug is caught immediately across Debug, ASan/UBSan, TSan, Fuzz, and Debug/Instrumented OOM suites (while Release OOM/Allocation suites also exercise the Release path and its fallbacks).
2. **Unchanged public verification contract**: `BytecodeProgram::Create`, `VerifyProgram`, `ProgramBuilder::Build`, `ProgramBuilder::BuildShared`, and default `LowerPlan` / `LowerPlanShared` / `LowerPlanSharedReusing` always run full `VerifyBuilderInput` and preserve all `ProgramVerificationMetrics` fields (`analysis_words`, `processed_edge_words`, `reachable_instruction_count`, `maximum_subroutine_depth`, `owned_bytes`).
3. **VM summary & accept/reject parity**: `TryFinalizeTrustedSimpleRead` validates result-column UTF-8 and affinity identically to `VerifyBuilderInput` (preventing Debug-vs-Release accept/reject divergence), produces bit-for-bit identical `ProgramExecutionSummary` for all single-scope reads handled by `TryVerifyAndAnalyzeSingleScopeFast` (including `CurrentTimeInstruction`), and produces equivalent `Vm::Impl::Initialize` state, `requires_database_snapshot`, `owned_bytes`, `reachable_instruction_count`, and `maximum_subroutine_depth` across all eligible reads.
4. **Layering preserved**: `ProgramVerificationMode`, `TrustedInternalReleaseBypassCompiledIn`, and `TryFinalizeTrustedSimpleRead` live strictly inside `bytecode`; `lowering` forwards the option; `session` opts in at the single internal hot-SELECT call site. Lower layers never depend on upper layers.

## Consequences

- Release `WriteSession` read prepares bypass the ~40 KB CFG dataflow verifier on common single-scope SELECT statements, reducing both prepare CPU cost and active 4 KB instruction pages without duplicating compiler tracks or weakening Debug/Sanitizer/Fuzz/public-API safety.
- External or untrusted bytecode callers continue to receive full static verification with zero API breakage.
