include(FetchContent)

if(NOT DEFINED BUILD_GMOCK)
  set(BUILD_GMOCK OFF)
endif()
if(NOT DEFINED INSTALL_GTEST)
  set(INSTALL_GTEST OFF)
endif()
if(NOT DEFINED gtest_force_shared_crt)
  set(gtest_force_shared_crt ON)
endif()

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG 52eb8108c5bdec04579160ae17225d66034bd723
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(googletest)

add_executable(
  modern_sqlite_unit_tests
  bootstrap/toolchain_test.cpp
  unit/api/cpp23_database_api_test.cpp
  unit/base/bytes_test.cpp
  unit/base/coding_test.cpp
  unit/base/compiler_arena_test.cpp
  unit/base/compiler_continuation_test.cpp
  unit/base/result_test.cpp
  unit/binder/bound_select_test_support.cpp
  unit/binder/bound_select_aggregates_and_clauses_test.cpp
  unit/binder/bound_select_aliases_and_storage_test.cpp
  unit/binder/bound_select_ddl_and_dml_test.cpp
  unit/binder/bound_select_indexes_and_joins_test.cpp
  unit/binder/bound_select_names_and_compounds_test.cpp
  unit/bytecode/program_test_support.cpp
  unit/bytecode/program_capabilities_and_relations_test.cpp
  unit/bytecode/program_coroutines_and_subroutines_test.cpp
  unit/bytecode/program_fast_verify_test.cpp
  unit/bytecode/program_limits_and_builder_test.cpp
  unit/bytecode/program_refill_and_dataflow_test.cpp
  unit/catalog/catalog_test.cpp
  unit/catalog/catalog_loader_test.cpp
  unit/diagnostics/storage_inspector_test.cpp
  unit/format/record_codec_test.cpp
  unit/lowering/plan_lowering_test_support.cpp
  unit/lowering/plan_lowering_compounds_and_streaming_test.cpp
  unit/lowering/plan_lowering_expressions_and_aggregates_test.cpp
  unit/lowering/plan_lowering_joined_phases_test.cpp
  unit/lowering/plan_lowering_joins_and_ordering_test.cpp
  unit/lowering/plan_lowering_mutations_and_indexes_test.cpp
  unit/lowering/plan_lowering_schema_and_limits_test.cpp
  unit/lowering/plan_lowering_values_and_dml_core_test.cpp
  unit/optimizer/physical_plan_test_support.cpp
  unit/optimizer/physical_plan_access_and_ranges_test.cpp
  unit/optimizer/physical_plan_bounds_and_mutations_test.cpp
  unit/optimizer/physical_plan_joins_and_compounds_test.cpp
  unit/optimizer/optimizer_c2_test.cpp
  unit/pager/pager_test.cpp
  unit/pager/write_pager_unit_test_support.cpp
  unit/pager/write_pager_handoffs_and_recovery_test.cpp
  unit/pager/write_pager_transactions_and_pins_test.cpp
  unit/planner/logical_plan_test.cpp
  unit/platform/vfs_test.cpp
  unit/runtime/collation_test.cpp
  unit/runtime/fts5_format_test.cpp
  unit/runtime/function_registry_test.cpp
  unit/runtime/math_string_functions_test.cpp
  unit/runtime/sql_value_test.cpp
  unit/session/concurrency_locking_test.cpp
  unit/session/core_expressions_test_support.cpp
  unit/session/core_expressions_joins_and_aggregates_test.cpp
  unit/session/core_expressions_scalars_and_subqueries_test.cpp
  unit/session/wal_mode_test.cpp
  unit/session/wal_concurrent_scaling_test.cpp
  unit/session/wal_begin_concurrent_test.cpp
  unit/session/corrupt_image_fuzz_test.cpp
  unit/session/durability_and_fault_injection_test.cpp
  unit/session/optimize_and_auto_vacuum_test.cpp
  unit/session/stage_cf_fuzz_test.cpp
  unit/session/constraints_and_insert_select_test.cpp
  unit/session/views_and_triggers_test.cpp
  unit/session/foreign_keys_test.cpp
  unit/session/upsert_returning_strict_test.cpp
  unit/session/generated_columns_test.cpp
  unit/session/partial_index_test.cpp
  unit/session/expression_index_test.cpp
  unit/session/update_from_test.cpp
  unit/session/without_rowid_write_test.cpp
  unit/session/alter_table_test.cpp
  unit/session/drop_table_ctas_test.cpp
  unit/session/temp_table_and_attach_test.cpp
  unit/session/vacuum_test.cpp
  unit/session/core_pragmas_test.cpp
  unit/session/explain_and_pragma_tvf_test.cpp
  unit/session/in_memory_and_extensions_test.cpp
  unit/session/json1_test.cpp
  unit/session/fts5_test.cpp
  unit/session/optimizer_c2_execution_test_support.cpp
  unit/session/optimizer_c2_aggregates_and_pipeline_test.cpp
  unit/session/optimizer_c2_queries_and_fast_ops_test.cpp
  unit/session/virtual_table_test.cpp
  unit/session/window_function_test.cpp
  unit/session/read_session_test_support.cpp
  unit/session/read_session_compounds_and_subqueries_test.cpp
  unit/session/read_session_defaults_and_aggregates_test.cpp
  unit/session/read_session_instrumentation_and_work_test.cpp
  unit/session/read_session_replay_and_cursors_test.cpp
  unit/session/write_session_test_support.cpp
  unit/session/write_session_dml_and_catalog_test.cpp
  unit/session/write_session_fast_paths_and_caching_test.cpp
  unit/session/write_session_transactions_and_wal_test.cpp
  unit/storage/btree/cursor_test_support.cpp
  unit/storage/btree/cursor_navigation_and_prefix_test.cpp
  unit/storage/btree/cursor_overflow_and_instrumentation_test.cpp
  unit/storage/btree/database_test.cpp
  unit/storage/btree/page_test.cpp
  unit/storage/btree/writer_internal_test_support.cpp
  unit/storage/btree/writer_internal_cursors_and_bounds_test.cpp
  unit/storage/btree/writer_internal_dividers_and_roots_test.cpp
  unit/storage/btree/writer_internal_ownership_and_balance_test.cpp
  unit/storage/btree/writer_test_support.cpp
  unit/storage/btree/writer_fast_paths_and_hints_test.cpp
  unit/storage/btree/writer_lifecycle_and_freelist_test.cpp
  unit/storage/btree/writer_peers_and_index_ops_test.cpp
  unit/storage/cache/page_cache_test.cpp
  unit/storage/database_format_test.cpp
  unit/storage/journal/journal_test.cpp
  unit/storage/journal/rollback_journal_unit_test_support.cpp
  unit/storage/journal/rollback_journal_failures_and_savepoints_test.cpp
  unit/storage/journal/rollback_journal_header_and_playback_test.cpp
  unit/storage/journal/wal_format_test.cpp
  unit/storage/page_bitvec_test.cpp
  unit/syntax/ast_test_support.cpp
  unit/syntax/ast_ddl_and_validation_test.cpp
  unit/syntax/ast_expressions_and_tables_test.cpp
  unit/syntax/lexer_test.cpp
  unit/syntax/parser_test.cpp
  unit/temporary_storage/bounded_top_n_test.cpp
  unit/temporary_storage/ephemeral_relation_test.cpp
  unit/temporary_storage/record_sorter_test.cpp
  unit/temporary_storage/temporary_storage_test.cpp
  unit/text/text_test.cpp
  unit/transaction/transaction_coordinator_test.cpp
  unit/vm/vm_test_support.cpp
  unit/vm/vm_cursors_and_aggregates_test.cpp
  unit/vm/vm_expressions_and_coroutines_test.cpp
  unit/vm/vm_relations_and_hash_ops_test.cpp
  unit/vm/vm_subroutines_and_mutations_test.cpp
  format/record_codec_golden_test.cpp
)
target_include_directories(
  modern_sqlite_unit_tests
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_unit_tests
  PRIVATE
    modern_sqlite::modern_sqlite
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_unit_tests PRIVATE)
modern_sqlite_enable_coverage(modern_sqlite_unit_tests)
modern_sqlite_enable_clang_tidy(modern_sqlite_unit_tests)

include(GoogleTest)
if(WIN32)
  add_executable(modern_sqlite_windows_vfs_probe platform/windows_vfs_probe.cpp)
  target_link_libraries(modern_sqlite_windows_vfs_probe PRIVATE modern_sqlite::platform)
  target_include_directories(modern_sqlite_windows_vfs_probe PRIVATE "${PROJECT_SOURCE_DIR}")
  modern_sqlite_set_project_warnings(modern_sqlite_windows_vfs_probe PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_windows_vfs_probe)
  add_executable(modern_sqlite_windows_vfs_oom_test platform/windows_vfs_oom_test.cpp)
  target_link_libraries(modern_sqlite_windows_vfs_oom_test PRIVATE modern_sqlite::platform)
  target_include_directories(modern_sqlite_windows_vfs_oom_test PRIVATE "${PROJECT_SOURCE_DIR}")
  modern_sqlite_set_project_warnings(modern_sqlite_windows_vfs_oom_test PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_windows_vfs_oom_test)
  add_test(NAME platform.windows_vfs_oom COMMAND modern_sqlite_windows_vfs_oom_test)
  set_tests_properties(platform.windows_vfs_oom PROPERTIES LABELS "unit;platform" TIMEOUT 10)
  add_executable(
    modern_sqlite_windows_vfs_tests
    platform/windows_vfs_test.cpp
  )
  target_link_libraries(
    modern_sqlite_windows_vfs_tests
    PRIVATE
      modern_sqlite::platform
      GTest::gtest_main
  )
  modern_sqlite_set_project_warnings(modern_sqlite_windows_vfs_tests PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_windows_vfs_tests)
  add_dependencies(modern_sqlite_windows_vfs_tests modern_sqlite_windows_vfs_probe)
  gtest_discover_tests(
    modern_sqlite_windows_vfs_tests
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 30
    PROPERTIES
      LABELS unit
      TIMEOUT 10
  )
endif()

set(
  MODERN_SQLITE_CTEST_UNIT_SHARDS
  "0"
  CACHE STRING
  "When > 0, run modern_sqlite_unit_tests as N GoogleTest shard batches instead of per-test CTest processes"
)

set(_modern_sqlite_sanitizer_serial_properties)
set(_modern_sqlite_unit_discovery_filter)
set(_modern_sqlite_unit_timeout 10)
if(MODERN_SQLITE_ENABLE_ASAN)
  set(_modern_sqlite_sanitizer_serial_properties RUN_SERIAL TRUE)
  set(_modern_sqlite_unit_timeout 30)
  set(_modern_sqlite_sanitizer_serial_unit_filter "ReadLowering*.*")
  if(NOT MODERN_SQLITE_CTEST_UNIT_SHARDS GREATER 0)
    gtest_discover_tests(
      modern_sqlite_unit_tests
      DISCOVERY_MODE PRE_TEST
      DISCOVERY_TIMEOUT 30
      TEST_FILTER "${_modern_sqlite_sanitizer_serial_unit_filter}"
      PROPERTIES
        LABELS unit
        TIMEOUT ${_modern_sqlite_unit_timeout}
        ${_modern_sqlite_sanitizer_serial_properties}
    )
    set(_modern_sqlite_unit_discovery_filter
      TEST_FILTER "-${_modern_sqlite_sanitizer_serial_unit_filter}")
  endif()
endif()

if(MODERN_SQLITE_CTEST_UNIT_SHARDS GREATER 0)
  math(EXPR _modern_sqlite_last_unit_shard "${MODERN_SQLITE_CTEST_UNIT_SHARDS} - 1")
  foreach(_modern_sqlite_unit_shard RANGE 0 ${_modern_sqlite_last_unit_shard})
    add_test(
      NAME unit.modern_sqlite_unit_tests.shard_${_modern_sqlite_unit_shard}
      COMMAND modern_sqlite_unit_tests --gtest_brief=1
    )
    set_tests_properties(
      unit.modern_sqlite_unit_tests.shard_${_modern_sqlite_unit_shard}
      PROPERTIES
        LABELS unit
        TIMEOUT 180
        ENVIRONMENT "GTEST_TOTAL_SHARDS=${MODERN_SQLITE_CTEST_UNIT_SHARDS};GTEST_SHARD_INDEX=${_modern_sqlite_unit_shard}"
    )
  endforeach()
else()
  gtest_discover_tests(
    modern_sqlite_unit_tests
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 30
    ${_modern_sqlite_unit_discovery_filter}
    PROPERTIES
      LABELS unit
      TIMEOUT ${_modern_sqlite_unit_timeout}
  )
endif()

add_executable(
  modern_sqlite_record_codec_allocation_test
  unit/format/record_codec_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_record_codec_allocation_test
  PRIVATE modern_sqlite::storage
)
modern_sqlite_set_project_warnings(modern_sqlite_record_codec_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_record_codec_allocation_test)
add_test(
  NAME format.record_codec_allocation
  COMMAND modern_sqlite_record_codec_allocation_test
)

add_executable(
  modern_sqlite_crash_worker
  unit/session/crash_recovery_worker.cpp
)
target_link_libraries(
  modern_sqlite_crash_worker
  PRIVATE modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_crash_worker PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_crash_worker)

add_executable(
  modern_sqlite_crash_recovery_test
  unit/session/multiprocess_crash_recovery_test.cpp
)
target_link_libraries(
  modern_sqlite_crash_recovery_test
  PRIVATE
    modern_sqlite::modern_sqlite
    GTest::gtest
)
add_dependencies(modern_sqlite_crash_recovery_test modern_sqlite_crash_worker)
modern_sqlite_set_project_warnings(modern_sqlite_crash_recovery_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_crash_recovery_test)
add_test(
  NAME session.multiprocess_crash_recovery
  COMMAND
    modern_sqlite_crash_recovery_test
    "--worker=$<TARGET_FILE:modern_sqlite_crash_worker>"
    --gtest_brief=1
)
set_tests_properties(
  session.multiprocess_crash_recovery
  PROPERTIES
    LABELS unit
    PROCESSORS 4
    TIMEOUT 120
    ${_modern_sqlite_sanitizer_serial_properties}
)
add_executable(
  modern_sqlite_compiler_continuation_allocation_test
  unit/base/compiler_continuation_allocation_test.cpp
)
target_include_directories(
  modern_sqlite_compiler_continuation_allocation_test PRIVATE "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_compiler_continuation_allocation_test PRIVATE modern_sqlite::base
)
modern_sqlite_set_project_warnings(modern_sqlite_compiler_continuation_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_compiler_continuation_allocation_test)
add_test(
  NAME base.compiler_continuation_allocation
  COMMAND modern_sqlite_compiler_continuation_allocation_test
)
set_tests_properties(
  base.compiler_continuation_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)
set_tests_properties(
  format.record_codec_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_sql_value_allocation_test
  unit/runtime/sql_value_allocation_test.cpp
)
target_include_directories(
  modern_sqlite_sql_value_allocation_test
  PRIVATE "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_sql_value_allocation_test
  PRIVATE modern_sqlite::runtime
)
modern_sqlite_set_project_warnings(modern_sqlite_sql_value_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_sql_value_allocation_test)
add_test(
  NAME runtime.sql_value_allocation
  COMMAND modern_sqlite_sql_value_allocation_test
)
set_tests_properties(runtime.sql_value_allocation PROPERTIES LABELS unit TIMEOUT 10)

add_executable(
  modern_sqlite_aggregate_function_oom_test
  unit/runtime/aggregate_function_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_aggregate_function_oom_test
  PRIVATE modern_sqlite::runtime
)
modern_sqlite_set_project_warnings(modern_sqlite_aggregate_function_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_aggregate_function_oom_test)
add_test(
  NAME runtime.aggregate_function_oom
  COMMAND modern_sqlite_aggregate_function_oom_test
)
set_tests_properties(
  runtime.aggregate_function_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_record_sorter_oom_test
  unit/temporary_storage/record_sorter_oom_test.cpp
)
target_include_directories(
  modern_sqlite_record_sorter_oom_test
  PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_record_sorter_oom_test
  PRIVATE modern_sqlite::storage
)
modern_sqlite_set_project_warnings(modern_sqlite_record_sorter_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_record_sorter_oom_test)
add_test(
  NAME temporary_storage.record_sorter_oom
  COMMAND modern_sqlite_record_sorter_oom_test
)
set_tests_properties(
  temporary_storage.record_sorter_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_record_sorter_allocation_test
  unit/temporary_storage/record_sorter_allocation_test.cpp
)
target_include_directories(
  modern_sqlite_record_sorter_allocation_test
  PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_record_sorter_allocation_test
  PRIVATE modern_sqlite::storage
)
modern_sqlite_set_project_warnings(modern_sqlite_record_sorter_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_record_sorter_allocation_test)
add_test(
  NAME temporary_storage.record_sorter_allocation
  COMMAND modern_sqlite_record_sorter_allocation_test
)
set_tests_properties(
  temporary_storage.record_sorter_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_bounded_top_n_oom_test
  unit/temporary_storage/bounded_top_n_oom_test.cpp
)
target_include_directories(
  modern_sqlite_bounded_top_n_oom_test
  PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_bounded_top_n_oom_test
  PRIVATE modern_sqlite::storage
)
modern_sqlite_set_project_warnings(modern_sqlite_bounded_top_n_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_bounded_top_n_oom_test)
add_test(
  NAME temporary_storage.bounded_top_n_oom
  COMMAND modern_sqlite_bounded_top_n_oom_test
)
set_tests_properties(
  temporary_storage.bounded_top_n_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

foreach(kind allocation oom)
  add_executable(
    modern_sqlite_ephemeral_relation_${kind}_test
    unit/temporary_storage/ephemeral_relation_${kind}_test.cpp
  )
  target_include_directories(
    modern_sqlite_ephemeral_relation_${kind}_test
    PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  )
  target_link_libraries(
    modern_sqlite_ephemeral_relation_${kind}_test
    PRIVATE modern_sqlite::storage
  )
  modern_sqlite_set_project_warnings(modern_sqlite_ephemeral_relation_${kind}_test PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_ephemeral_relation_${kind}_test)
  add_test(
    NAME temporary_storage.ephemeral_relation_${kind}
    COMMAND modern_sqlite_ephemeral_relation_${kind}_test
  )
  set_tests_properties(
    temporary_storage.ephemeral_relation_${kind}
    PROPERTIES
      LABELS unit
      TIMEOUT 20
  )
endforeach()

foreach(kind allocation oom)
  add_executable(
    modern_sqlite_page_bitvec_${kind}_test
    unit/storage/page_bitvec_${kind}_test.cpp
  )
  target_link_libraries(
    modern_sqlite_page_bitvec_${kind}_test
    PRIVATE modern_sqlite::pager
  )
  modern_sqlite_set_project_warnings(modern_sqlite_page_bitvec_${kind}_test PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_page_bitvec_${kind}_test)
  add_test(
    NAME storage.page_bitvec_${kind}
    COMMAND modern_sqlite_page_bitvec_${kind}_test
  )
  set_tests_properties(storage.page_bitvec_${kind} PROPERTIES LABELS unit TIMEOUT 10)
endforeach()

add_executable(
  modern_sqlite_page_cache_allocation_test
  unit/storage/cache/page_cache_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_page_cache_allocation_test
  PRIVATE modern_sqlite::pager
)
modern_sqlite_set_project_warnings(modern_sqlite_page_cache_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_page_cache_allocation_test)
add_test(
  NAME storage.page_cache_allocation
  COMMAND modern_sqlite_page_cache_allocation_test
)
set_tests_properties(storage.page_cache_allocation PROPERTIES LABELS unit TIMEOUT 10)

add_executable(
  modern_sqlite_page_cache_oom_test
  unit/storage/cache/page_cache_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_page_cache_oom_test
  PRIVATE modern_sqlite::pager
)
modern_sqlite_set_project_warnings(modern_sqlite_page_cache_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_page_cache_oom_test)
add_test(
  NAME storage.page_cache_oom
  COMMAND modern_sqlite_page_cache_oom_test
)
set_tests_properties(storage.page_cache_oom PROPERTIES LABELS unit TIMEOUT 10)

add_executable(
  modern_sqlite_btree_cursor_allocation_test
  unit/storage/btree/cursor_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_btree_cursor_allocation_test
  PRIVATE modern_sqlite::storage
)
target_include_directories(
  modern_sqlite_btree_cursor_allocation_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
modern_sqlite_set_project_warnings(modern_sqlite_btree_cursor_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_btree_cursor_allocation_test)
add_test(
  NAME btree.cursor_allocation
  COMMAND modern_sqlite_btree_cursor_allocation_test
)
set_tests_properties(btree.cursor_allocation PROPERTIES LABELS unit TIMEOUT 10)

add_executable(
  modern_sqlite_btree_writer_internal_oom_test
  unit/storage/btree/writer_internal_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_btree_writer_internal_oom_test
  PRIVATE modern_sqlite::storage
)
target_include_directories(
  modern_sqlite_btree_writer_internal_oom_test
  PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
)
modern_sqlite_set_project_warnings(modern_sqlite_btree_writer_internal_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_btree_writer_internal_oom_test)
add_test(
  NAME btree.writer_internal_oom
  COMMAND modern_sqlite_btree_writer_internal_oom_test
)
set_tests_properties(btree.writer_internal_oom PROPERTIES LABELS unit TIMEOUT 20)

add_executable(
  modern_sqlite_transaction_coordinator_oom_test
  unit/transaction/transaction_coordinator_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_transaction_coordinator_oom_test
  PRIVATE modern_sqlite::storage
)
target_include_directories(
  modern_sqlite_transaction_coordinator_oom_test
  PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
)
modern_sqlite_set_project_warnings(modern_sqlite_transaction_coordinator_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_transaction_coordinator_oom_test)
add_test(
  NAME transaction.coordinator_oom
  COMMAND modern_sqlite_transaction_coordinator_oom_test
)
set_tests_properties(transaction.coordinator_oom PROPERTIES LABELS unit TIMEOUT 20)

add_executable(
  modern_sqlite_read_session_model_test
  model/read_session_model_test.cpp
)
target_link_libraries(
  modern_sqlite_read_session_model_test
  PRIVATE
    modern_sqlite::modern_sqlite
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_read_session_model_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_read_session_model_test)
gtest_discover_tests(
  modern_sqlite_read_session_model_test
  DISCOVERY_MODE PRE_TEST
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS model
    TIMEOUT 10
)

add_executable(
  modern_sqlite_write_session_model_test
  model/write_session_model_test.cpp
)
target_include_directories(
  modern_sqlite_write_session_model_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_write_session_model_test
  PRIVATE
    modern_sqlite::modern_sqlite
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_write_session_model_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_session_model_test)
gtest_discover_tests(
  modern_sqlite_write_session_model_test
  DISCOVERY_MODE PRE_TEST
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS model
    TIMEOUT 20
)

add_executable(
  modern_sqlite_write_session_crash_test
  compatibility/write_session_crash_harness.cpp
  compatibility/write_session_crash_test.cpp
)
target_include_directories(
  modern_sqlite_write_session_crash_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_write_session_crash_test
  PRIVATE
    modern_sqlite::modern_sqlite
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_write_session_crash_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_session_crash_test)
gtest_discover_tests(
  modern_sqlite_write_session_crash_test
  DISCOVERY_MODE PRE_TEST
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS compatibility
    TIMEOUT 30
)

add_executable(
  modern_sqlite_read_fuzz_smoke_test
  fuzz/database_image_fuzz.cpp
  fuzz/read_fuzz_smoke_test.cpp
  fuzz/read_sql_fuzz.cpp
)
target_link_libraries(
  modern_sqlite_read_fuzz_smoke_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_read_fuzz_smoke_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_read_fuzz_smoke_test)
add_test(
  NAME fuzz.read_smoke
  COMMAND
    modern_sqlite_read_fuzz_smoke_test
    "${PROJECT_SOURCE_DIR}/tests/fixtures/read_compatibility/sqlite-3.54.0-read-compatibility.db"
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/read_sql"
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/read_database"
    "${PROJECT_SOURCE_DIR}/tests/fixtures/joined_index/sqlite-3.54.0-joined-index.db"
)
set_tests_properties(
  fuzz.read_smoke
  PROPERTIES
    LABELS fuzz
    TIMEOUT ${_modern_sqlite_unit_timeout}
)

add_executable(
  modern_sqlite_write_fuzz_smoke_test
  fuzz/write_database_image_fuzz.cpp
  fuzz/write_sql_fuzz.cpp
  fuzz/write_fuzz_smoke_test.cpp
)
target_link_libraries(
  modern_sqlite_write_fuzz_smoke_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_write_fuzz_smoke_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_fuzz_smoke_test)
add_test(
  NAME fuzz.write_smoke
  COMMAND
    modern_sqlite_write_fuzz_smoke_test
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/write_sql"
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/write_database"
    "${PROJECT_SOURCE_DIR}/tests/fixtures/read_compatibility/sqlite-3.54.0-read-compatibility.db"
)
set_tests_properties(
  fuzz.write_smoke
  PROPERTIES
    LABELS fuzz
    TIMEOUT 20
)

add_executable(
  modern_sqlite_binary_formats_fuzz_smoke_test
  fuzz/wal_frame_fuzz.cpp
  fuzz/jsonb_fuzz.cpp
  fuzz/fts5_deserialize_fuzz.cpp
  fuzz/binary_formats_fuzz_smoke_test.cpp
)
target_link_libraries(
  modern_sqlite_binary_formats_fuzz_smoke_test
  PRIVATE
    modern_sqlite::c_api
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_binary_formats_fuzz_smoke_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_binary_formats_fuzz_smoke_test)
add_test(
  NAME fuzz.binary_formats_smoke
  COMMAND modern_sqlite_binary_formats_fuzz_smoke_test
)
set_tests_properties(
  fuzz.binary_formats_smoke
  PROPERTIES
    LABELS fuzz
    TIMEOUT 60
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_executable(
  modern_sqlite_jsonb_fts5_oom_test
  unit/runtime/jsonb_fts5_oom_test.cpp
)
target_include_directories(
  modern_sqlite_jsonb_fts5_oom_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_jsonb_fts5_oom_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_jsonb_fts5_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_jsonb_fts5_oom_test)
add_test(
  NAME runtime.jsonb_fts5_oom
  COMMAND modern_sqlite_jsonb_fts5_oom_test
)
set_tests_properties(
  runtime.jsonb_fts5_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 60
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_executable(
  modern_sqlite_wal_mvcc_vacuum_oom_test
  unit/session/wal_mvcc_vacuum_oom_test.cpp
)
target_include_directories(
  modern_sqlite_wal_mvcc_vacuum_oom_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_wal_mvcc_vacuum_oom_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_wal_mvcc_vacuum_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_wal_mvcc_vacuum_oom_test)
add_test(
  NAME session.wal_mvcc_vacuum_oom
  COMMAND modern_sqlite_wal_mvcc_vacuum_oom_test
)
set_tests_properties(
  session.wal_mvcc_vacuum_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 120
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_executable(
  modern_sqlite_c_api_oom_test
  unit/api/c_api_oom_test.cpp
)
target_include_directories(
  modern_sqlite_c_api_oom_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(
  modern_sqlite_c_api_oom_test
  PRIVATE
    modern_sqlite::c_api
)
modern_sqlite_set_project_warnings(modern_sqlite_c_api_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_c_api_oom_test)
add_test(
  NAME api.c_api_oom
  COMMAND modern_sqlite_c_api_oom_test
)
set_tests_properties(
  api.c_api_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 60
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_executable(
  modern_sqlite_bytecode_allocation_test
  unit/bytecode/program_allocation_test.cpp
)
target_include_directories(modern_sqlite_bytecode_allocation_test PRIVATE "${PROJECT_SOURCE_DIR}")
target_link_libraries(
  modern_sqlite_bytecode_allocation_test
  PRIVATE
    modern_sqlite::bytecode
)
modern_sqlite_set_project_warnings(modern_sqlite_bytecode_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_bytecode_allocation_test)
add_test(
  NAME bytecode.program_allocation
  COMMAND modern_sqlite_bytecode_allocation_test
)
set_tests_properties(
  bytecode.program_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_journal_allocation_test
  unit/storage/journal/journal_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_journal_allocation_test
  PRIVATE
    modern_sqlite::pager
)
modern_sqlite_set_project_warnings(modern_sqlite_journal_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_journal_allocation_test)
add_test(
  NAME journal.allocation
  COMMAND modern_sqlite_journal_allocation_test
)
set_tests_properties(
  journal.allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_journal_oom_test
  unit/storage/journal/journal_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_journal_oom_test
  PRIVATE
    modern_sqlite::pager
)
modern_sqlite_set_project_warnings(modern_sqlite_journal_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_journal_oom_test)
add_test(
  NAME journal.oom
  COMMAND modern_sqlite_journal_oom_test
)
set_tests_properties(
  journal.oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_rollback_journal_allocation_test
  unit/storage/journal/rollback_journal_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_rollback_journal_allocation_test
  PRIVATE
    modern_sqlite::pager
)
modern_sqlite_set_project_warnings(modern_sqlite_rollback_journal_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_rollback_journal_allocation_test)
add_test(
  NAME journal.rollback_allocation
  COMMAND modern_sqlite_rollback_journal_allocation_test
)
set_tests_properties(
  journal.rollback_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_write_pager_allocation_test
  unit/pager/write_pager_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_write_pager_allocation_test
  PRIVATE
    modern_sqlite::pager
)
modern_sqlite_set_project_warnings(
  modern_sqlite_write_pager_allocation_test
  PRIVATE
)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_pager_allocation_test)
add_test(
  NAME pager.write_allocation
  COMMAND modern_sqlite_write_pager_allocation_test
)
set_tests_properties(
  pager.write_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_write_pager_oom_test
  unit/pager/write_pager_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_write_pager_oom_test
  PRIVATE
    modern_sqlite::pager
)
modern_sqlite_set_project_warnings(
  modern_sqlite_write_pager_oom_test
  PRIVATE
)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_pager_oom_test)
add_test(
  NAME pager.write_oom
  COMMAND modern_sqlite_write_pager_oom_test
)
set_tests_properties(
  pager.write_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_rollback_journal_oom_test
  unit/storage/journal/rollback_journal_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_rollback_journal_oom_test
  PRIVATE
    modern_sqlite::pager
)
modern_sqlite_set_project_warnings(modern_sqlite_rollback_journal_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_rollback_journal_oom_test)
add_test(
  NAME journal.rollback_oom
  COMMAND modern_sqlite_rollback_journal_oom_test
)
set_tests_properties(
  journal.rollback_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_binder_oom_test
  unit/binder/bound_select_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_binder_oom_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_binder_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_binder_oom_test)
add_test(
  NAME binder.bound_select_oom
  COMMAND modern_sqlite_binder_oom_test
)
set_tests_properties(
  binder.bound_select_oom
  PROPERTIES
    LABELS unit
    TIMEOUT ${_modern_sqlite_unit_timeout}
)

add_executable(
  modern_sqlite_binder_allocation_test
  unit/binder/bound_select_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_binder_allocation_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_binder_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_binder_allocation_test)
add_test(
  NAME binder.bound_select_allocation
  COMMAND modern_sqlite_binder_allocation_test
)
set_tests_properties(
  binder.bound_select_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_logical_plan_oom_test
  unit/planner/logical_plan_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_logical_plan_oom_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_logical_plan_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_logical_plan_oom_test)
add_test(
  NAME planner.logical_plan_oom
  COMMAND modern_sqlite_logical_plan_oom_test
)
set_tests_properties(
  planner.logical_plan_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_logical_plan_allocation_test
  unit/planner/logical_plan_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_logical_plan_allocation_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_logical_plan_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_logical_plan_allocation_test)
add_test(
  NAME planner.logical_plan_allocation
  COMMAND modern_sqlite_logical_plan_allocation_test
)
set_tests_properties(
  planner.logical_plan_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

find_package(Threads REQUIRED)

add_executable(
  modern_sqlite_optimizer_oom_test
  unit/optimizer/physical_plan_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_optimizer_oom_test
  PRIVATE
    modern_sqlite::planner
    Threads::Threads
)
modern_sqlite_set_project_warnings(modern_sqlite_optimizer_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_optimizer_oom_test)
add_test(
  NAME optimizer.physical_plan_oom
  COMMAND modern_sqlite_optimizer_oom_test
)
add_test(
  NAME optimizer.physical_plan_oom_thread_domains
  COMMAND modern_sqlite_optimizer_oom_test --verify-thread-domains
)
set_tests_properties(
  optimizer.physical_plan_oom
  optimizer.physical_plan_oom_thread_domains
  PROPERTIES
    LABELS unit
    TIMEOUT ${_modern_sqlite_unit_timeout}
    PROCESSORS 2
)

add_executable(
  modern_sqlite_optimizer_allocation_test
  unit/optimizer/physical_plan_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_optimizer_allocation_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_optimizer_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_optimizer_allocation_test)
add_test(
  NAME optimizer.physical_plan_allocation
  COMMAND modern_sqlite_optimizer_allocation_test
)
set_tests_properties(
  optimizer.physical_plan_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_plan_lowering_oom_test
  unit/lowering/plan_lowering_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_plan_lowering_oom_test
  PRIVATE
    modern_sqlite::lowering
    Threads::Threads
)
modern_sqlite_set_project_warnings(modern_sqlite_plan_lowering_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_plan_lowering_oom_test)
add_test(
  NAME lowering.plan_lowering_oom
  COMMAND modern_sqlite_plan_lowering_oom_test
)
add_test(
  NAME lowering.plan_lowering_oom_thread_domains
  COMMAND modern_sqlite_plan_lowering_oom_test --verify-thread-domains
)
set_tests_properties(
  lowering.plan_lowering_oom
  lowering.plan_lowering_oom_thread_domains
  PROPERTIES
    LABELS unit
    TIMEOUT ${_modern_sqlite_unit_timeout}
    PROCESSORS 2
)

add_executable(
  modern_sqlite_plan_lowering_allocation_test
  unit/lowering/plan_lowering_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_plan_lowering_allocation_test
  PRIVATE
    modern_sqlite::lowering
)
modern_sqlite_set_project_warnings(modern_sqlite_plan_lowering_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_plan_lowering_allocation_test)
add_test(
  NAME lowering.plan_lowering_allocation
  COMMAND modern_sqlite_plan_lowering_allocation_test
)
set_tests_properties(
  lowering.plan_lowering_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_vm_oom_test
  unit/vm/vm_oom_test.cpp
)
target_include_directories(
  modern_sqlite_vm_oom_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_vm_oom_test
  PRIVATE
    modern_sqlite::vm
)
modern_sqlite_set_project_warnings(modern_sqlite_vm_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_vm_oom_test)
add_test(
  NAME vm.oom
  COMMAND modern_sqlite_vm_oom_test
)
set_tests_properties(
  vm.oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_vm_allocation_test
  unit/vm/vm_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_vm_allocation_test
  PRIVATE
    modern_sqlite::vm
)
modern_sqlite_set_project_warnings(modern_sqlite_vm_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_vm_allocation_test)
add_test(
  NAME vm.allocation
  COMMAND modern_sqlite_vm_allocation_test
)
set_tests_properties(
  vm.allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_read_session_oom_test
  unit/session/read_session_oom_test.cpp
)

add_executable(
  modern_sqlite_write_session_oom_test
  unit/session/write_session_oom_test.cpp
)
target_include_directories(
  modern_sqlite_write_session_oom_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_write_session_oom_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_write_session_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_session_oom_test)
add_test(
  NAME session.write_session_oom
  COMMAND modern_sqlite_write_session_oom_test
)
set_tests_properties(
  session.write_session_oom
  PROPERTIES
    LABELS unit
    TIMEOUT ${_modern_sqlite_unit_timeout}
)

add_executable(
  modern_sqlite_write_session_allocation_test
  unit/session/write_session_allocation_test.cpp
)
target_include_directories(
  modern_sqlite_write_session_allocation_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  modern_sqlite_write_session_allocation_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_write_session_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_write_session_allocation_test)
add_test(
  NAME session.write_session_allocation
  COMMAND modern_sqlite_write_session_allocation_test
)
set_tests_properties(
  session.write_session_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_read_session_allocation_test
  unit/session/read_session_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_read_session_allocation_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_read_session_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_read_session_allocation_test)
add_test(
  NAME session.read_session_allocation
  COMMAND modern_sqlite_read_session_allocation_test
)
set_tests_properties(
  session.read_session_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)
target_link_libraries(
  modern_sqlite_read_session_oom_test
  PRIVATE
    modern_sqlite::modern_sqlite
)
modern_sqlite_set_project_warnings(modern_sqlite_read_session_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_read_session_oom_test)
if(WIN32)
  add_test(
    NAME session.read_session_oom_environment
    COMMAND modern_sqlite_read_session_oom_test --verify-native-environment
  )
  set_tests_properties(session.read_session_oom_environment PROPERTIES LABELS unit TIMEOUT 10)
endif()
foreach(partition RANGE 0 3)
  set(session_oom_test_name session.read_session_oom)
  if(partition GREATER 0)
    string(APPEND session_oom_test_name ".${partition}")
  endif()
  add_test(
    NAME "${session_oom_test_name}"
    COMMAND modern_sqlite_read_session_oom_test
      --allocation-partition "${partition}"
  )
  set_tests_properties("${session_oom_test_name}"
    PROPERTIES LABELS unit TIMEOUT 10 RESOURCE_LOCK session_read_oom_databases
      ${_modern_sqlite_sanitizer_serial_properties})
endforeach()

foreach(prepare_case IN ITEMS
    membership_queries
    membership_construction
    joined_distinct_order
    nested_scalar_aggregate
    correlated_alias_order
    aggregate_exists_capture
    nested_alias_capture
    exists_alias_order
    grouped_alias_capture
    full_join_range)
  foreach(partition RANGE 0 3)
    add_test(
      NAME session.read_session_oom.prepare_${prepare_case}.${partition}
      COMMAND modern_sqlite_read_session_oom_test
        --prepare-consumer "${prepare_case}"
        --allocation-partition "${partition}"
    )
    set_tests_properties(session.read_session_oom.prepare_${prepare_case}.${partition}
      PROPERTIES LABELS unit TIMEOUT 10 RESOURCE_LOCK session_read_oom_databases
        ${_modern_sqlite_sanitizer_serial_properties})
  endforeach()
endforeach()

foreach(consumer_case IN ITEMS
    scalar_membership
    correlated_membership
    compound_membership
    aggregate_union_all
    aggregate_demand_one
    cross_order
    cross_demand_one
    joined_ordered_aggregate
    joined_grouping
    joined_distinct_set
    left_grouping
    left_demand_one
    using_grouping
    natural_left_demand_one
    right_grouping
    natural_right_demand_one
    full_grouping
    natural_full_demand_one
    scalar_order
    scalar_grouped
    exists_intersect
    correlated_order
    correlated_grouped
    correlated_set
    correlated_joined_aggregate
    joined_index_full_aggregate
    joined_index_scalar_group
    joined_index_distinct_set
    joined_noncovering_full_aggregate
    joined_noncovering_scalar_group
    joined_noncovering_distinct_set
    joined_range_full_aggregate
    joined_range_scalar_group
    joined_range_distinct_set
    ordered_blocks
    ordered_blocks_resume
    ordered_inner)
  if(consumer_case STREQUAL "natural_right_demand_one"
     OR consumer_case STREQUAL "natural_full_demand_one")
    foreach(partition RANGE 0 3)
      add_test(
        NAME session.read_session_oom.${consumer_case}.${partition}
        COMMAND modern_sqlite_read_session_oom_test
          --temporary-consumer "${consumer_case}"
          --allocation-partition "${partition}"
      )
      set_tests_properties(session.read_session_oom.${consumer_case}.${partition}
        PROPERTIES LABELS unit TIMEOUT 10)
    endforeach()
  else()
    add_test(
      NAME session.read_session_oom.${consumer_case}
      COMMAND modern_sqlite_read_session_oom_test
        --temporary-consumer "${consumer_case}"
    )
    set_tests_properties(session.read_session_oom.${consumer_case}
      PROPERTIES LABELS unit TIMEOUT 10)
  endif()
endforeach()
add_test(
  NAME session.read_session_oom.invalid_selector
  COMMAND modern_sqlite_read_session_oom_test --temporary-consumer unknown
)
set_tests_properties(session.read_session_oom.invalid_selector
  PROPERTIES LABELS unit TIMEOUT 10 WILL_FAIL TRUE)
add_test(
  NAME session.read_session_oom.invalid_prepare_selector
  COMMAND modern_sqlite_read_session_oom_test --prepare-consumer unknown
)
set_tests_properties(session.read_session_oom.invalid_prepare_selector
  PROPERTIES LABELS unit TIMEOUT 10 WILL_FAIL TRUE)
add_test(
  NAME session.read_session_oom.invalid_partition
  COMMAND modern_sqlite_read_session_oom_test
    --temporary-consumer natural_right_demand_one --allocation-partition 4
)
set_tests_properties(session.read_session_oom.invalid_partition
  PROPERTIES LABELS unit TIMEOUT 10 WILL_FAIL TRUE)
add_test(
  NAME session.read_session_oom.invalid_combined_partition
  COMMAND modern_sqlite_read_session_oom_test --allocation-partition 4
)
set_tests_properties(session.read_session_oom.invalid_combined_partition
  PROPERTIES LABELS unit TIMEOUT 10 WILL_FAIL TRUE)

add_executable(
  modern_sqlite_storage_inspector_oom_test
  unit/diagnostics/storage_inspector_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_storage_inspector_oom_test
  PRIVATE
    modern_sqlite::diagnostics
)
modern_sqlite_set_project_warnings(modern_sqlite_storage_inspector_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_storage_inspector_oom_test)
add_test(
  NAME diagnostics.storage_inspector_oom
  COMMAND modern_sqlite_storage_inspector_oom_test
)
set_tests_properties(
  diagnostics.storage_inspector_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_lexer_allocation_test
  unit/syntax/lexer_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_lexer_allocation_test
  PRIVATE
    modern_sqlite::syntax
)
modern_sqlite_set_project_warnings(modern_sqlite_lexer_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_lexer_allocation_test)
add_test(
  NAME syntax.lexer_allocation
  COMMAND modern_sqlite_lexer_allocation_test
)
set_tests_properties(
  syntax.lexer_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_catalog_allocation_test
  unit/catalog/catalog_allocation_test.cpp
)
target_link_libraries(
  modern_sqlite_catalog_allocation_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_catalog_allocation_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_catalog_allocation_test)
add_test(
  NAME catalog.lookup_allocation
  COMMAND modern_sqlite_catalog_allocation_test
)
set_tests_properties(
  catalog.lookup_allocation
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_catalog_loader_oom_test
  unit/catalog/catalog_loader_oom_test.cpp
)
target_link_libraries(
  modern_sqlite_catalog_loader_oom_test
  PRIVATE
    modern_sqlite::planner
)
modern_sqlite_set_project_warnings(modern_sqlite_catalog_loader_oom_test PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_catalog_loader_oom_test)
add_test(
  NAME catalog.loader_oom
  COMMAND modern_sqlite_catalog_loader_oom_test
)
set_tests_properties(
  catalog.loader_oom
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

if(UNIX)
  add_executable(
    modern_sqlite_posix_tests
    platform/posix_vfs_test.cpp
  )
  target_link_libraries(
    modern_sqlite_posix_tests
    PRIVATE
      modern_sqlite::platform
      GTest::gtest_main
  )
  modern_sqlite_set_project_warnings(modern_sqlite_posix_tests PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_posix_tests)
  gtest_discover_tests(
    modern_sqlite_posix_tests
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 30
    PROPERTIES
      LABELS platform
      TIMEOUT 10
  )
endif()

add_executable(
  modern_sqlite_instrumentation_tests
  unit/instrumentation/counters_test.cpp
)
target_link_libraries(
  modern_sqlite_instrumentation_tests
  PRIVATE
    modern_sqlite::instrumentation
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_instrumentation_tests PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_instrumentation_tests)
gtest_discover_tests(
  modern_sqlite_instrumentation_tests
  DISCOVERY_MODE PRE_TEST
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

add_executable(
  modern_sqlite_instrumentation_disabled_tests
  unit/instrumentation/disabled_test.cpp
)
target_include_directories(
  modern_sqlite_instrumentation_disabled_tests
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
)
target_link_libraries(
  modern_sqlite_instrumentation_disabled_tests
  PRIVATE
    modern_sqlite_project_options
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_instrumentation_disabled_tests PRIVATE)
modern_sqlite_enable_clang_tidy(modern_sqlite_instrumentation_disabled_tests)
gtest_discover_tests(
  modern_sqlite_instrumentation_disabled_tests
  DISCOVERY_MODE PRE_TEST
  DISCOVERY_TIMEOUT 30
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

enable_language(C)

add_library(
  modern_sqlite_sample_loadable_ext
  SHARED
    unit/api/sample_loadable_ext.c
)
target_include_directories(
  modern_sqlite_sample_loadable_ext
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/include/modern_sqlite/api"
)
set_target_properties(
  modern_sqlite_sample_loadable_ext
  PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    PREFIX ""
    OUTPUT_NAME "sample_loadable_ext"
    POSITION_INDEPENDENT_CODE ON
)

add_executable(
  modern_sqlite_c_api_tests
  unit/api/c_api_ecosystem_test.cpp
  unit/api/c_api_loadext_test.cpp
  unit/api/c_api_metadata_vfs_test.cpp
  unit/api/c_api_test_support.cpp
  unit/api/c_api_core_and_statements_test.cpp
  unit/api/c_api_indexes_and_concurrency_test.cpp
)
add_dependencies(
  modern_sqlite_c_api_tests
  modern_sqlite_sample_loadable_ext
)
target_compile_definitions(
  modern_sqlite_c_api_tests
  PRIVATE
    "MODERN_SQLITE_SAMPLE_EXT_PATH=\"$<TARGET_FILE:modern_sqlite_sample_loadable_ext>\""
)
target_link_libraries(
  modern_sqlite_c_api_tests
  PRIVATE
    modern_sqlite::c_api
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_c_api_tests PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_c_api_tests)
modern_sqlite_enable_clang_tidy(modern_sqlite_c_api_tests)
add_test(
  NAME api.c_api_tests
  COMMAND modern_sqlite_c_api_tests --gtest_brief=1
)
set_tests_properties(
  api.c_api_tests
  PROPERTIES
    LABELS unit
    TIMEOUT 30
)

add_library(
  modern_sqlite_sqllogictest_lib
  STATIC
    sqllogictest/sqllogictest_runner.cpp
)
target_include_directories(
  modern_sqlite_sqllogictest_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/sqllogictest"
)
target_link_libraries(
  modern_sqlite_sqllogictest_lib
  PUBLIC
    modern_sqlite::c_api
)
modern_sqlite_set_project_warnings(modern_sqlite_sqllogictest_lib PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_sqllogictest_lib)
modern_sqlite_enable_clang_tidy(modern_sqlite_sqllogictest_lib)

add_executable(
  modern_sqlite_sqllogictest_runner
  sqllogictest/sqllogictest_main.cpp
)
target_link_libraries(
  modern_sqlite_sqllogictest_runner
  PRIVATE
    modern_sqlite_sqllogictest_lib
)
modern_sqlite_set_project_warnings(modern_sqlite_sqllogictest_runner PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_sqllogictest_runner)
modern_sqlite_enable_clang_tidy(modern_sqlite_sqllogictest_runner)

add_executable(
  modern_sqlite_sqllogictest_runner_test
  sqllogictest/sqllogictest_runner_test.cpp
)
target_link_libraries(
  modern_sqlite_sqllogictest_runner_test
  PRIVATE
    modern_sqlite_sqllogictest_lib
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_sqllogictest_runner_test PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_sqllogictest_runner_test)
modern_sqlite_enable_clang_tidy(modern_sqlite_sqllogictest_runner_test)

add_test(
  NAME sqllogictest.runner_unit
  COMMAND modern_sqlite_sqllogictest_runner_test --gtest_brief=1
)
set_tests_properties(
  sqllogictest.runner_unit
  PROPERTIES
    LABELS unit
    TIMEOUT ${_modern_sqlite_unit_timeout}
)

set(_modern_sqlite_slt_timeout 30)
if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
  set(_modern_sqlite_slt_timeout 120)
endif()
set(_modern_sqlite_slt_corpus_files
  01_select_expressions
  02_joins_and_subqueries
  03_aggregates_and_groupby
  04_window_functions
  05_cte_and_recursive
  06_dml_constraints_upsert_returning
  07_ddl_views_triggers_fk
  08_transactions_indexes_pragmas
  09_json1_and_tvfs
  10_sqllogictest_random_stress
  11_sqllogictest_multiway_and_collations
  12_v1_formal_hardening
  13_official_slt_and_modern_parity
)
foreach(_modern_sqlite_slt_suite IN LISTS _modern_sqlite_slt_corpus_files)
  add_test(
    NAME sqllogictest.${_modern_sqlite_slt_suite}
    COMMAND modern_sqlite_sqllogictest_runner --file
      "${CMAKE_CURRENT_SOURCE_DIR}/sqllogictest/corpus/${_modern_sqlite_slt_suite}.test"
  )
  set_tests_properties(
    sqllogictest.${_modern_sqlite_slt_suite}
    PROPERTIES
      LABELS "unit;compatibility"
      TIMEOUT ${_modern_sqlite_slt_timeout}
  )
endforeach()

set(_modern_sqlite_official_slt_timeout 60)
if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
  set(_modern_sqlite_official_slt_timeout 180)
endif()
set(_modern_sqlite_official_slt_files
  select1
  select2
  select3
  select5
  evidence/in1
  evidence/in2
  evidence/slt_lang_createtrigger
  evidence/slt_lang_dropindex
  evidence/slt_lang_droptable
  evidence/slt_lang_droptrigger
  evidence/slt_lang_dropview
  evidence/slt_lang_reindex
  evidence/slt_lang_replace
  evidence/slt_lang_update
  index/commute/10/slt_good_10
  index/random/1000/slt_good_4
  index/view/10/slt_good_6
  random/aggregates/slt_good_129
  random/groupby/slt_good_13
  random/select/slt_good_124
)
foreach(_modern_sqlite_official_file IN LISTS _modern_sqlite_official_slt_files)
  string(REPLACE "/" "." _modern_sqlite_official_name "${_modern_sqlite_official_file}")
  add_test(
    NAME sqllogictest.official.${_modern_sqlite_official_name}
    COMMAND modern_sqlite_sqllogictest_runner --file
      "${CMAKE_CURRENT_SOURCE_DIR}/sqllogictest/official/${_modern_sqlite_official_file}.test"
  )
  set_tests_properties(
    sqllogictest.official.${_modern_sqlite_official_name}
    PROPERTIES
      LABELS "unit;compatibility"
      TIMEOUT ${_modern_sqlite_official_slt_timeout}
  )
endforeach()

enable_language(C)
add_executable(
  modern_sqlite_c_api_c11_smoke_test
  unit/api/c_api_smoke_test.c
)
target_link_libraries(
  modern_sqlite_c_api_c11_smoke_test
  PRIVATE
    modern_sqlite::c_api
)
set_target_properties(
  modern_sqlite_c_api_c11_smoke_test
  PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    LINKER_LANGUAGE CXX
)
if(MSVC)
  target_compile_options(modern_sqlite_c_api_c11_smoke_test PRIVATE /W4 /WX)
else()
  target_compile_options(
    modern_sqlite_c_api_c11_smoke_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()
modern_sqlite_enable_sanitizers(modern_sqlite_c_api_c11_smoke_test)
add_test(
  NAME api.c_api_c11_smoke
  COMMAND modern_sqlite_c_api_c11_smoke_test
)
set_tests_properties(
  api.c_api_c11_smoke
  PROPERTIES
    LABELS unit
    TIMEOUT 10
)

if(MODERN_SQLITE_BUILD_SHARED_C_API)
  add_executable(
    modern_sqlite_c_api_shared_test
    unit/api/c_api_smoke_test.c
  )
  target_link_libraries(
    modern_sqlite_c_api_shared_test
    PRIVATE
      modern_sqlite::c_api_shared
  )
  set_target_properties(
    modern_sqlite_c_api_shared_test
    PROPERTIES
      C_STANDARD 11
      C_STANDARD_REQUIRED ON
      C_EXTENSIONS OFF
  )
  if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN OR MODERN_SQLITE_ENABLE_COVERAGE)
    set_target_properties(modern_sqlite_c_api_shared_test PROPERTIES LINKER_LANGUAGE CXX)
  endif()
  if(MSVC)
    target_compile_options(modern_sqlite_c_api_shared_test PRIVATE /W4 /WX)
  else()
    target_compile_options(
      modern_sqlite_c_api_shared_test
      PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
    )
  endif()
  if(WIN32)
    add_custom_command(
      TARGET modern_sqlite_c_api_shared_test
      POST_BUILD
      COMMAND
        "${CMAKE_COMMAND}" -E copy_if_different
        "$<TARGET_FILE:modern_sqlite_c_api_shared>"
        "$<TARGET_FILE_DIR:modern_sqlite_c_api_shared_test>"
    )
  endif()
  modern_sqlite_enable_sanitizers(modern_sqlite_c_api_shared_test)
  add_test(
    NAME api.c_api_shared_c11_smoke
    COMMAND modern_sqlite_c_api_shared_test
  )
  set_tests_properties(
    api.c_api_shared_c11_smoke
    PROPERTIES
      LABELS unit
      TIMEOUT 10
  )
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(
      NAME api.c_api_shared_symbol_exports
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tools/check_shared_exports.py"
        "$<TARGET_FILE:modern_sqlite_c_api_shared>"
    )
    set_tests_properties(
      api.c_api_shared_symbol_exports
      PROPERTIES
        LABELS unit
        TIMEOUT 60
    )
  endif()
endif()

add_executable(
  modern_sqlite_formal_verification_tests
  formal/storage_invariants_model_test.cpp
  formal/btree_search_and_lifecycle_model_test.cpp
  formal/metamorphic_query_test.cpp
  formal/stateful_engine_model_test.cpp
)
target_link_libraries(
  modern_sqlite_formal_verification_tests
  PRIVATE
    modern_sqlite::modern_sqlite
    GTest::gtest_main
)
modern_sqlite_set_project_warnings(modern_sqlite_formal_verification_tests PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_formal_verification_tests)
modern_sqlite_enable_clang_tidy(modern_sqlite_formal_verification_tests)

foreach(_modern_sqlite_formal_suite IN ITEMS
    FormalStorageInvariants
    FormalMetamorphicQueries
    FormalStatefulModel)
  add_test(
    NAME formal.${_modern_sqlite_formal_suite}
    COMMAND modern_sqlite_formal_verification_tests
      "--gtest_filter=${_modern_sqlite_formal_suite}.*"
      --gtest_brief=1
  )
  set_tests_properties(
    formal.${_modern_sqlite_formal_suite}
    PROPERTIES
      LABELS "unit;model"
      TIMEOUT ${_modern_sqlite_slt_timeout}
  )
endforeach()

find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
add_test(
  NAME performance.read_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest discover
    -s tests/performance
    -p "read_performance_tool_test.py"
)
set_tests_properties(
  performance.read_performance_tool
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.write_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest
    tests/performance/write_performance_tool_test.py
)
set_tests_properties(
  performance.write_performance_tool
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.index_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest
    tests.performance.index_performance_tool_test
)
set_tests_properties(
  performance.index_performance_tool
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.order_by_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest
    tests.performance.order_by_performance_tool_test
)
set_tests_properties(
  performance.order_by_performance_tool
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.distinct_compound_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest
    tests.performance.distinct_compound_performance_tool_test
)
add_test(
  NAME performance.aggregate_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}" -m unittest tests.performance.aggregate_performance_tool_test
)
set_tests_properties(
  performance.aggregate_performance_tool
  PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.in_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}" -m unittest tests.performance.in_performance_tool_test
)
set_tests_properties(
  performance.in_performance_tool
  PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.native_parser_adapter
  COMMAND
    "${Python3_EXECUTABLE}" -m unittest tests.performance.native_parser_adapter_test
)
set_tests_properties(
  performance.native_parser_adapter
  PROPERTIES LABELS performance TIMEOUT 10 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.preparation_performance_tool
  COMMAND
    "${Python3_EXECUTABLE}" -m unittest tests.performance.preparation_performance_tool_test
)
set_tests_properties(
  performance.preparation_performance_tool
  PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
if(MODERN_SQLITE_BUILD_BENCHMARKS)
  add_test(
    NAME performance.preparation_benchmark_contract
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/preparation_benchmark_test.py"
      --timing "$<TARGET_FILE:modern_sqlite_preparation_benchmark>"
      --diagnostics "$<TARGET_FILE:modern_sqlite_preparation_diagnostics>"
      --database "${PROJECT_SOURCE_DIR}/tests/fixtures/order_by_performance/ordered.db"
  )
  set_tests_properties(
    performance.preparation_benchmark_contract
    PROPERTIES LABELS performance TIMEOUT 60 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/benchmarks/preparation-baseline-v1.json")
  add_test(
    NAME performance.preparation_baseline_validation
    COMMAND
      "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/preparation_performance.py"
      validate-historical-baseline --repository-root "${PROJECT_SOURCE_DIR}"
      --baseline "${PROJECT_SOURCE_DIR}/benchmarks/preparation-baseline-v1.json"
  )
  set_tests_properties(
    performance.preparation_baseline_validation
    PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
add_test(
  NAME performance.cached_schema_preparation_validation
  COMMAND
    "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/preparation_performance.py"
    validate-historical-baseline --repository-root "${PROJECT_SOURCE_DIR}"
    --baseline "${PROJECT_SOURCE_DIR}/benchmarks/cached-schema-preparation-v1.json"
)
set_tests_properties(
  performance.cached_schema_preparation_validation
  PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.preparation_closure_validation
  COMMAND
    "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/preparation_performance.py"
    validate-historical-baseline --repository-root "${PROJECT_SOURCE_DIR}"
    --baseline "${PROJECT_SOURCE_DIR}/benchmarks/preparation-closure-v1.json"
)
set_tests_properties(
  performance.preparation_closure_validation
  PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.aggregate_baseline_validation
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tools/aggregate_performance.py"
    validate-historical-baseline
    --repository-root "${PROJECT_SOURCE_DIR}"
    --workloads "${PROJECT_SOURCE_DIR}/tests/performance/aggregate-workloads-v1.json"
    --baseline "${PROJECT_SOURCE_DIR}/benchmarks/aggregate-baseline-v1"
)
set_tests_properties(
  performance.aggregate_baseline_validation
  PROPERTIES LABELS performance TIMEOUT 30 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
set_tests_properties(
  performance.distinct_compound_performance_tool
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
if(EXISTS "${PROJECT_SOURCE_DIR}/benchmarks/read-baseline-v1/aggregate.json")
  add_test(
    NAME performance.read_baseline_validation
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tools/read_performance.py"
      validate-historical-baseline
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/read-workloads-v1.json"
      --baseline "${PROJECT_SOURCE_DIR}/benchmarks/read-baseline-v1"
  )
  set_tests_properties(
    performance.read_baseline_validation
    PROPERTIES
      LABELS performance
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/benchmarks/index-baseline-v1/aggregate.json")
  add_test(
    NAME performance.index_baseline_validation
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tools/index_performance.py"
      validate-historical-baseline
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/index-workloads-v1.json"
      --baseline "${PROJECT_SOURCE_DIR}/benchmarks/index-baseline-v1"
  )
  set_tests_properties(
    performance.index_baseline_validation
    PROPERTIES
      LABELS performance
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
add_test(
  NAME performance.order_by_baseline_validation
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tools/order_by_performance.py"
    validate-historical-baseline
    --repository-root "${PROJECT_SOURCE_DIR}"
    --workloads "${PROJECT_SOURCE_DIR}/tests/performance/order-by-workloads-v1.json"
    --baseline "${PROJECT_SOURCE_DIR}/benchmarks/order-by-baseline-v1"
)
set_tests_properties(
  performance.order_by_baseline_validation
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.in_baseline_validation
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tools/in_performance.py"
    validate-historical-baseline
    --repository-root "${PROJECT_SOURCE_DIR}"
    --workloads "${PROJECT_SOURCE_DIR}/tests/performance/in-workloads-v1.json"
    --baseline "${PROJECT_SOURCE_DIR}/benchmarks/in-baseline-v1"
)
set_tests_properties(
  performance.in_baseline_validation
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
add_test(
  NAME performance.distinct_compound_baseline_validation
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tools/distinct_compound_performance.py"
    validate-historical-baseline
    --repository-root "${PROJECT_SOURCE_DIR}"
    --workloads
      "${PROJECT_SOURCE_DIR}/tests/performance/distinct-compound-workloads-v1.json"
    --baseline
      "${PROJECT_SOURCE_DIR}/benchmarks/distinct-compound-baseline-v1"
)
set_tests_properties(
  performance.distinct_compound_baseline_validation
  PROPERTIES
    LABELS performance
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
if(TARGET modern_sqlite_benchmark_sqlite)
  add_executable(
    modern_sqlite_write_pager_sqlite_compatibility
    compatibility/write_pager_sqlite_compatibility.cpp
  )
  target_link_libraries(
    modern_sqlite_write_pager_sqlite_compatibility
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(
    modern_sqlite_write_pager_sqlite_compatibility
    PRIVATE
  )
  modern_sqlite_enable_clang_tidy(
    modern_sqlite_write_pager_sqlite_compatibility
  )
  add_test(
    NAME compatibility.write_pager_sqlite
    COMMAND modern_sqlite_write_pager_sqlite_compatibility
  )
  set_tests_properties(
    compatibility.write_pager_sqlite
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
  )

  add_executable(
    modern_sqlite_btree_writer_sqlite_compatibility
    compatibility/btree_writer_crash_compatibility.cpp
    compatibility/btree_writer_sqlite_compatibility.cpp
  )
  target_include_directories(
    modern_sqlite_btree_writer_sqlite_compatibility
    PRIVATE
      "${PROJECT_SOURCE_DIR}"
  )
  target_link_libraries(
    modern_sqlite_btree_writer_sqlite_compatibility
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(
    modern_sqlite_btree_writer_sqlite_compatibility
    PRIVATE
  )
  modern_sqlite_enable_clang_tidy(
    modern_sqlite_btree_writer_sqlite_compatibility
  )
  add_test(
    NAME compatibility.btree_writer_sqlite
    COMMAND modern_sqlite_btree_writer_sqlite_compatibility
  )
  set_tests_properties(
    compatibility.btree_writer_sqlite
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
  )
  if(WIN32)
    set_tests_properties(compatibility.btree_writer_sqlite PROPERTIES PROCESSORS 8)
    add_executable(
      modern_sqlite_btree_writer_process_tests
      compatibility/btree_writer_process_test.cpp
    )
    target_include_directories(
      modern_sqlite_btree_writer_process_tests
      PRIVATE "${PROJECT_SOURCE_DIR}"
    )
    target_link_libraries(
      modern_sqlite_btree_writer_process_tests
      PRIVATE modern_sqlite::modern_sqlite GTest::gtest
    )
    modern_sqlite_set_project_warnings(modern_sqlite_btree_writer_process_tests PRIVATE)
    modern_sqlite_enable_clang_tidy(modern_sqlite_btree_writer_process_tests)
    add_dependencies(
      modern_sqlite_btree_writer_process_tests
      modern_sqlite_btree_writer_sqlite_compatibility
    )
    gtest_discover_tests(
      modern_sqlite_btree_writer_process_tests
      DISCOVERY_MODE PRE_TEST
      DISCOVERY_TIMEOUT 30
      PROPERTIES LABELS unit TIMEOUT 10
    )
  endif()

  add_executable(
    modern_sqlite_transaction_sqlite_compatibility
    compatibility/transaction_sqlite_compatibility.cpp
  )
  target_include_directories(
    modern_sqlite_transaction_sqlite_compatibility
    PRIVATE
      "${PROJECT_SOURCE_DIR}"
  )
  target_link_libraries(
    modern_sqlite_transaction_sqlite_compatibility
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(
    modern_sqlite_transaction_sqlite_compatibility
    PRIVATE
  )
  modern_sqlite_enable_clang_tidy(
    modern_sqlite_transaction_sqlite_compatibility
  )
  add_test(
    NAME compatibility.transaction_sqlite
    COMMAND modern_sqlite_transaction_sqlite_compatibility
  )
  set_tests_properties(
    compatibility.transaction_sqlite
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
  )

  add_executable(
    modern_sqlite_write_session_sqlite_compatibility
    compatibility/write_session_crash_harness.cpp
    compatibility/write_session_sqlite_compatibility_support.cpp
    compatibility/write_session_sqlite_compatibility_core.cpp
    compatibility/write_session_sqlite_compatibility_dml.cpp
    compatibility/write_session_sqlite_compatibility_ddl.cpp
    compatibility/write_session_sqlite_compatibility.cpp
  )
  target_include_directories(
    modern_sqlite_write_session_sqlite_compatibility
    PRIVATE
      "${PROJECT_SOURCE_DIR}"
  )
  target_link_libraries(
    modern_sqlite_write_session_sqlite_compatibility
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(
    modern_sqlite_write_session_sqlite_compatibility
    PRIVATE
  )
  modern_sqlite_enable_clang_tidy(
    modern_sqlite_write_session_sqlite_compatibility
  )
  add_test(
    NAME compatibility.write_session_sqlite
    COMMAND modern_sqlite_write_session_sqlite_compatibility
  )
  set_tests_properties(
    compatibility.write_session_sqlite
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
  )
  add_test(
    NAME compatibility.write_session_sqlite_invalid_case
    COMMAND
      modern_sqlite_write_session_sqlite_compatibility
      --case
      missing-case
  )
  set_tests_properties(
    compatibility.write_session_sqlite_invalid_case
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
      WILL_FAIL TRUE
  )
  add_test(
    NAME compatibility.write_session_sqlite_page_case
    COMMAND
      modern_sqlite_write_session_sqlite_compatibility
      --case
      page-size-512
  )
  set_tests_properties(
    compatibility.write_session_sqlite_page_case
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
  )
  add_test(
    NAME compatibility.write_session_sqlite_crash_case
    COMMAND
      modern_sqlite_write_session_sqlite_compatibility
      --case
      implicit-insert
      --cut
      1
      --durability
      volatile
  )
  set_tests_properties(
    compatibility.write_session_sqlite_crash_case
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
  )

  add_executable(
    modern_sqlite_rollback_journal_fixture
    compatibility/rollback_journal_fixture.cpp
  )
  target_link_libraries(
    modern_sqlite_rollback_journal_fixture
    PRIVATE
      modern_sqlite_benchmark_sqlite
      modern_sqlite_project_options
  )
  modern_sqlite_set_project_warnings(
    modern_sqlite_rollback_journal_fixture
    PRIVATE
  )
  modern_sqlite_enable_clang_tidy(modern_sqlite_rollback_journal_fixture)
  add_test(
    NAME compatibility.rollback_journal_fixture_regeneration
    COMMAND
      modern_sqlite_rollback_journal_fixture
      --verify
      "${PROJECT_SOURCE_DIR}/tests/fixtures/rollback_journal"
  )
  set_tests_properties(
    compatibility.rollback_journal_fixture_regeneration
    PROPERTIES
      LABELS compatibility
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
if(TARGET modern_sqlite_read_benchmark AND
   TARGET modern_sqlite_read_diagnostics AND
   TARGET modern_sqlite_write_benchmark AND
   TARGET modern_sqlite_write_diagnostics)
  add_test(
    NAME performance.read_benchmark_cli
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/read_benchmark_cli_test.py"
      --timing-binary "$<TARGET_FILE:modern_sqlite_read_benchmark>"
      --diagnostic-binary "$<TARGET_FILE:modern_sqlite_read_diagnostics>"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/read-workloads-v1.json"
  )
  set_tests_properties(
    performance.read_benchmark_cli
    PROPERTIES
      LABELS performance
      TIMEOUT 300
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  if(TARGET modern_sqlite_index_benchmark AND
     TARGET modern_sqlite_index_diagnostics AND
     EXISTS "${PROJECT_SOURCE_DIR}/tests/fixtures/index_performance/indexed.db")
    add_test(
      NAME performance.index_benchmark_cli
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/performance/index_benchmark_cli_test.py"
        --timing-binary "$<TARGET_FILE:modern_sqlite_index_benchmark>"
        --diagnostic-binary "$<TARGET_FILE:modern_sqlite_index_diagnostics>"
        --repository-root "${PROJECT_SOURCE_DIR}"
        --workloads "${PROJECT_SOURCE_DIR}/tests/performance/index-workloads-v1.json"
    )
    set_tests_properties(
      performance.index_benchmark_cli
      PROPERTIES
        LABELS performance
        TIMEOUT 300
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endif()
  if(TARGET modern_sqlite_order_by_benchmark AND
     TARGET modern_sqlite_order_by_diagnostics AND
     EXISTS "${PROJECT_SOURCE_DIR}/tests/fixtures/index_performance/indexed.db")
    add_test(
      NAME performance.order_by_benchmark_cli
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/performance/order_by_benchmark_cli_test.py"
        --timing-binary "$<TARGET_FILE:modern_sqlite_order_by_benchmark>"
        --diagnostic-binary "$<TARGET_FILE:modern_sqlite_order_by_diagnostics>"
        --repository-root "${PROJECT_SOURCE_DIR}"
        --workloads "${PROJECT_SOURCE_DIR}/tests/performance/order-by-workloads-v1.json"
    )
    set_tests_properties(
      performance.order_by_benchmark_cli
      PROPERTIES
        LABELS performance
        TIMEOUT 300
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endif()
  if(TARGET modern_sqlite_distinct_compound_benchmark AND
     TARGET modern_sqlite_distinct_compound_diagnostics AND
     EXISTS "${PROJECT_SOURCE_DIR}/tests/fixtures/order_by_performance/ordered.db")
    add_test(
      NAME performance.distinct_compound_benchmark_cli
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/performance/distinct_compound_benchmark_cli_test.py"
        --timing-binary "$<TARGET_FILE:modern_sqlite_distinct_compound_benchmark>"
        --diagnostic-binary "$<TARGET_FILE:modern_sqlite_distinct_compound_diagnostics>"
        --repository-root "${PROJECT_SOURCE_DIR}"
        --workloads
          "${PROJECT_SOURCE_DIR}/tests/performance/distinct-compound-workloads-v1.json"
    )
    set_tests_properties(
      performance.distinct_compound_benchmark_cli
      PROPERTIES
        LABELS performance
        TIMEOUT 300
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endif()
  if(TARGET modern_sqlite_order_by_benchmark AND
     TARGET modern_sqlite_order_by_diagnostics AND
     EXISTS "${PROJECT_SOURCE_DIR}/tests/fixtures/order_by_performance/ordered.db")
    add_test(
      NAME performance.in_benchmark_cli
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/performance/in_benchmark_cli_test.py"
        --timing-binary "$<TARGET_FILE:modern_sqlite_order_by_benchmark>"
        --diagnostic-binary "$<TARGET_FILE:modern_sqlite_order_by_diagnostics>"
        --repository-root "${PROJECT_SOURCE_DIR}"
        --workloads "${PROJECT_SOURCE_DIR}/tests/performance/in-workloads-v1.json"
    )
    set_tests_properties(
      performance.in_benchmark_cli
      PROPERTIES LABELS performance TIMEOUT 300 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endif()
  if(TARGET modern_sqlite_aggregate_benchmark AND TARGET modern_sqlite_aggregate_diagnostics)
    add_test(
      NAME performance.aggregate_benchmark_cli
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/performance/aggregate_benchmark_cli_test.py"
        --timing-binary "$<TARGET_FILE:modern_sqlite_aggregate_benchmark>"
        --diagnostic-binary "$<TARGET_FILE:modern_sqlite_aggregate_diagnostics>"
        --repository-root "${PROJECT_SOURCE_DIR}"
        --workloads "${PROJECT_SOURCE_DIR}/tests/performance/aggregate-workloads-v1.json"
    )
    set_tests_properties(
      performance.aggregate_benchmark_cli
      PROPERTIES LABELS performance TIMEOUT 300 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endif()
  add_test(
    NAME performance.write_benchmark_cli
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/write_benchmark_cli_test.py"
      --binary "${PROJECT_BINARY_DIR}/modern_sqlite_write_benchmark"
      --diagnostic-binary
        "${PROJECT_BINARY_DIR}/modern_sqlite_write_diagnostics"
      --schema-fixture
        "${PROJECT_SOURCE_DIR}/tests/fixtures/write_performance/schema.db"
      --populated-fixture
        "${PROJECT_SOURCE_DIR}/tests/fixtures/write_performance/populated.db"
      --workloads
        "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v2.json"
      --suite smoke
  )
  set_tests_properties(
    performance.write_benchmark_cli
    PROPERTIES
      LABELS performance
      TIMEOUT 180
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  file(READ "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v2.json" write_workloads_json)
  string(JSON write_case_count LENGTH "${write_workloads_json}" cases)
  math(EXPR write_last_case "${write_case_count} - 1")
  foreach(write_engine IN ITEMS modern sqlite)
    foreach(write_profile IN ITEMS engine-default matched-durable)
      string(REPLACE "-" "_" write_profile_id "${write_profile}")
      foreach(write_case_index RANGE 0 ${write_last_case})
        string(JSON write_case GET "${write_workloads_json}" cases ${write_case_index} id)
        string(REPLACE "-" "_" write_case_id "${write_case}")
        set(write_diagnostic_test
          "performance.write_benchmark_diagnostic_${write_engine}_${write_profile_id}_${write_case_id}"
        )
        add_test(
          NAME "${write_diagnostic_test}"
          COMMAND
            "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/performance/write_benchmark_cli_test.py"
            --binary "${PROJECT_BINARY_DIR}/modern_sqlite_write_benchmark"
            --diagnostic-binary "${PROJECT_BINARY_DIR}/modern_sqlite_write_diagnostics"
            --schema-fixture "${PROJECT_SOURCE_DIR}/tests/fixtures/write_performance/schema.db"
            --populated-fixture "${PROJECT_SOURCE_DIR}/tests/fixtures/write_performance/populated.db"
            --workloads "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v2.json"
            --suite diagnostic
            --engine "${write_engine}"
            --profile "${write_profile}"
            --case "${write_case}"
        )
        set_tests_properties(
          "${write_diagnostic_test}"
          PROPERTIES LABELS performance TIMEOUT 630 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
      endforeach()
    endforeach()
  endforeach()
  add_test(
    NAME performance.read_fixture_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/read_fixture_regeneration_test.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/read-workloads-v1.json"
      --profile
      "${PROJECT_SOURCE_DIR}/tests/compatibility/sqlite-oracle-profile-v1.json"
      --sqlite-library "$<TARGET_FILE:modern_sqlite_benchmark_sqlite_shared>"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
  )
  set_tests_properties(
    performance.read_fixture_regeneration
    PROPERTIES
      LABELS performance
      TIMEOUT 300
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME performance.index_fixture_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/index_fixture_regeneration_test.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --profile
        "${PROJECT_SOURCE_DIR}/tests/compatibility/sqlite-oracle-profile-v1.json"
      --sqlite-library "$<TARGET_FILE:modern_sqlite_benchmark_sqlite_shared>"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
  )
  set_tests_properties(
    performance.index_fixture_regeneration
    PROPERTIES
      LABELS performance
      TIMEOUT 300
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME performance.order_by_fixture_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/order_by_fixture_regeneration_test.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --profile
        "${PROJECT_SOURCE_DIR}/tests/compatibility/sqlite-oracle-profile-v1.json"
      --sqlite-library "$<TARGET_FILE:modern_sqlite_benchmark_sqlite_shared>"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
  )
  set_tests_properties(
    performance.order_by_fixture_regeneration
    PROPERTIES
      LABELS performance
      TIMEOUT 300
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME performance.write_fixture_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/write_fixture_regeneration_test.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v1.json"
      --profile
        "${PROJECT_SOURCE_DIR}/tests/compatibility/sqlite-oracle-profile-v1.json"
      --sqlite-library "$<TARGET_FILE:modern_sqlite_benchmark_sqlite_shared>"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
  )
  set_tests_properties(
    performance.write_fixture_regeneration
    PROPERTIES
      LABELS performance
      TIMEOUT 300
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/benchmarks/write-baseline-v1/run-manifest.json")
  add_test(
    NAME performance.write_baseline_historical_validation
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tools/write_performance_v2.py"
      validate-historical-baseline
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v1.json"
      --baseline "${PROJECT_SOURCE_DIR}/benchmarks/write-baseline-v1"
  )
  set_tests_properties(
    performance.write_baseline_historical_validation
    PROPERTIES
      LABELS performance
      TIMEOUT 60
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/benchmarks/write-baseline-v2/run-manifest.json")
  add_test(
    NAME performance.write_baseline_validation_v2
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tools/write_performance_v2.py"
      validate-historical-baseline
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v2.json"
      --baseline "${PROJECT_SOURCE_DIR}/benchmarks/write-baseline-v2"
  )
  set_tests_properties(
    performance.write_baseline_validation_v2
    PROPERTIES
      LABELS performance
      TIMEOUT 60
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()

add_test(
  NAME project.graph
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest discover
    -s tests/project
    -p "test_*.py"
)
set_tests_properties(
  project.graph
  PROPERTIES
    LABELS project
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)

add_test(
  NAME cmake.no_tests_is_error
  COMMAND
    "${CMAKE_CTEST_COMMAND}"
    --test-dir "${PROJECT_BINARY_DIR}"
    --label-regex modern_sqlite_intentionally_missing_label
    --no-tests=error
)
set_tests_properties(
  cmake.no_tests_is_error
  PROPERTIES
    LABELS cmake
    TIMEOUT 10
    WILL_FAIL TRUE
)

add_test(
  NAME cmake.clang_tidy_scope
  COMMAND
    "${CMAKE_COMMAND}"
    -S "${PROJECT_SOURCE_DIR}/tests/cmake/clang_tidy_scope"
    -B "${PROJECT_BINARY_DIR}/tests/clang-tidy-scope"
    -DMODERN_SQLITE_REPOSITORY_ROOT=${PROJECT_SOURCE_DIR}
)
set_tests_properties(
  cmake.clang_tidy_scope
  PROPERTIES
    LABELS cmake
    TIMEOUT 30
)

add_test(
  NAME cmake.sanitizer_scope
  COMMAND
    "${CMAKE_COMMAND}"
    -S "${PROJECT_SOURCE_DIR}/tests/cmake/sanitizer_scope"
    -B "${PROJECT_BINARY_DIR}/tests/sanitizer-scope"
    -DMODERN_SQLITE_REPOSITORY_ROOT=${PROJECT_SOURCE_DIR}
)
set_tests_properties(
  cmake.sanitizer_scope
  PROPERTIES
    LABELS cmake
    TIMEOUT 30
)

add_test(
  NAME tools.changed_clang_tidy_scope
  COMMAND
    "${Python3_EXECUTABLE}"
    -m unittest -v
    tests.tools.run_changed_clang_tidy_test.ProductionSourceScopeTest
)
set_tests_properties(
  tools.changed_clang_tidy_scope
  PROPERTIES
    LABELS tools
    TIMEOUT 10
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)

if(UNIX)
  foreach(analysis_suite IN ITEMS Execution Reuse Dependency)
    string(TOLOWER "${analysis_suite}" analysis_suffix)
    add_test(
      NAME "tools.changed_clang_tidy_${analysis_suffix}"
      COMMAND
        "${Python3_EXECUTABLE}" -m unittest -v
        "tests.tools.run_changed_clang_tidy_test.ReportedAnalysis${analysis_suite}Test"
    )
    set_tests_properties(
      "tools.changed_clang_tidy_${analysis_suffix}"
      PROPERTIES
        LABELS tools
        TIMEOUT 30
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endforeach()
endif()

set(_modern_sqlite_policy_owner_arguments -X importtime -m unittest -v)
add_test(
  NAME tools.ci_workflow_policy
  COMMAND
    "${Python3_EXECUTABLE}"
    ${_modern_sqlite_policy_owner_arguments}
    tests/tools/ci_workflow_policy_test.py
)
set_tests_properties(
  tools.ci_workflow_policy
  PROPERTIES
    LABELS tools
    TIMEOUT 30
    PROCESSORS 2
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)

add_test(
  NAME tools.verification
  COMMAND
    "${Python3_EXECUTABLE}" -m unittest
    "tests/tools/verification_test.py"
)
set_tests_properties(
  tools.verification
  PROPERTIES
    LABELS tools
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)

foreach(fast_local_suite IN ITEMS Execution Protocol Process Evidence)
  string(TOLOWER "${fast_local_suite}" fast_local_suffix)
  add_test(
    NAME "tools.fast_local_${fast_local_suffix}"
    COMMAND
      "${Python3_EXECUTABLE}" -m unittest
      "tests.tools.fast_tests_test.FastLocal${fast_local_suite}Test"
  )
  set_tests_properties(
    "tools.fast_local_${fast_local_suffix}"
    PROPERTIES
      LABELS tools
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endforeach()

if(WIN32)
  foreach(native_startup_contract IN ITEMS samples protocol exit ownership)
    add_test(
      NAME "tools.native_python_startup_${native_startup_contract}"
      COMMAND
        "${Python3_EXECUTABLE}" -m unittest -v
        "tests.tools.native_python_startup_observer_test.NativePythonStartupObserverTest.test_${native_startup_contract}"
    )
    set_tests_properties(
      "tools.native_python_startup_${native_startup_contract}"
      PROPERTIES
        LABELS tools
        TIMEOUT 10
        PROCESSORS 2
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endforeach()
endif()

add_test(
  NAME cli.storage_inspector
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/storage_inspector_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_inspect>"
    --fixture
      "${PROJECT_SOURCE_DIR}/tests/fixtures/storage_diagnostics/sqlite-3.54.0-storage.db"
    --golden
      "${PROJECT_SOURCE_DIR}/tests/golden/storage_inspector.json"
)
set_tests_properties(
  cli.storage_inspector
  PROPERTIES
    LABELS cli
    TIMEOUT 10
)

add_test(
  NAME tools.report_coverage
  COMMAND
    "${Python3_EXECUTABLE}" -m unittest
    "tests/tools/report_coverage_test.py"
)
set_tests_properties(
  tools.report_coverage
  PROPERTIES
    LABELS tools
    TIMEOUT 15
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)

set(_modern_sqlite_cli_shell_timeout 15)
if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
  set(_modern_sqlite_cli_shell_timeout 60)
endif()
add_test(
  NAME cli.modern_sqlite_shell
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/modern_sqlite_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_cli>"
)
set_tests_properties(
  cli.modern_sqlite_shell
  PROPERTIES
    LABELS cli
    TIMEOUT ${_modern_sqlite_cli_shell_timeout}
)

set(_modern_sqlite_pgo_trainer_timeout 60)
if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
  set(_modern_sqlite_pgo_trainer_timeout 120)
endif()
add_test(
  NAME cli.pgo_trainer
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/pgo_trainer_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_pgo_trainer>"
)
set_tests_properties(
  cli.pgo_trainer
  PROPERTIES
    LABELS cli
    TIMEOUT ${_modern_sqlite_pgo_trainer_timeout}
)

add_test(
  NAME cli.read_trace
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/read_trace_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_read_trace>"
    --fixture
      "${PROJECT_SOURCE_DIR}/tests/fixtures/session/sqlite-3.54.0-session-v1.db"
)
set_tests_properties(
  cli.read_trace
  PROPERTIES
    LABELS cli
    TIMEOUT 10
)

set(_modern_sqlite_read_compatibility_import_options "")
if(WIN32)
  set(_modern_sqlite_read_compatibility_import_options -X importtime)
endif()
add_test(
  NAME differential.read_compatibility_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    ${_modern_sqlite_read_compatibility_import_options}
    -m unittest
    -v
    tests/differential/read_compatibility_tool_test.py
)
set_tests_properties(
  differential.read_compatibility_tool
  PROPERTIES
    LABELS differential
    TIMEOUT 10
    PROCESSORS 2
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
if(WIN32)
  set_property(TEST differential.read_compatibility_tool PROPERTY TIMEOUT 30)
  set_property(
    TEST differential.read_compatibility_tool
    PROPERTY TIMEOUT_AFTER_MATCH
      10 [=[read-compatibility-progress \{"test":null,"phase":"module-ready",]=]
  )
endif()
unset(_modern_sqlite_read_compatibility_import_options)

set(_modern_sqlite_oracle_inputs
  "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
  "${MODERN_SQLITE_PINNED_SQLITE_C}"
  "${MODERN_SQLITE_PINNED_SQLITE_H}"
)
set(_modern_sqlite_oracle_input_count 0)
foreach(_oracle_input IN LISTS _modern_sqlite_oracle_inputs)
  if(NOT _oracle_input STREQUAL "")
    math(EXPR _modern_sqlite_oracle_input_count
      "${_modern_sqlite_oracle_input_count} + 1")
  endif()
endforeach()
if(NOT _modern_sqlite_oracle_input_count EQUAL 0
   AND NOT _modern_sqlite_oracle_input_count EQUAL 3
   AND NOT (
     MODERN_SQLITE_BUILD_BENCHMARKS
     AND MODERN_SQLITE_PINNED_SQLITE_LIBRARY STREQUAL ""
     AND NOT MODERN_SQLITE_PINNED_SQLITE_C STREQUAL ""
     AND NOT MODERN_SQLITE_PINNED_SQLITE_H STREQUAL ""
   ))
  message(FATAL_ERROR
    "Pinned SQLite oracle tests require the library, sqlite3.c, and sqlite3.h together")
endif()
if(_modern_sqlite_oracle_input_count EQUAL 3)
  set(_modern_sqlite_oracle_compiler_profile gcc-clang)
  if(MSVC)
    set(_modern_sqlite_oracle_compiler_profile msvc)
  endif()
  add_test(
    NAME differential.sqlite_oracle
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_test.py"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.sqlite_oracle
    PROPERTIES
      LABELS differential
      TIMEOUT 10
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.sqlite_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/read-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/read-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.sqlite_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.subquery_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/subquery-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/subquery-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.subquery_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.index_range_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/index-range-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/index-range-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.index_range_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.namespace_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/namespace-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/namespace-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.namespace_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.numeric_type_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/numeric-type-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/numeric-type-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.numeric_type_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.conditional_predicate_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/conditional-predicate-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/conditional-predicate-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.conditional_predicate_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  add_test(
    NAME differential.in_list_oracle_regeneration
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus
        "${PROJECT_SOURCE_DIR}/tests/compatibility/in-list-corpus-v1.json"
      --oracle
        "${PROJECT_SOURCE_DIR}/tests/compatibility/in-list-oracle-v1.json"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
  )
  set_tests_properties(
    differential.in_list_oracle_regeneration
    PROPERTIES
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()

set(_modern_sqlite_read_compatibility_parallel_options)
set(_modern_sqlite_read_compatibility_parallel_properties)
set(_modern_sqlite_read_compatibility_timeout 60)
if(MODERN_SQLITE_ENABLE_ASAN OR (APPLE AND CMAKE_BUILD_TYPE STREQUAL "Debug"))
  set(_modern_sqlite_read_compatibility_parallel_options --jobs 2)
  set(_modern_sqlite_read_compatibility_parallel_properties PROCESSORS 2)
endif()
if(MODERN_SQLITE_ENABLE_ASAN)
  set(_modern_sqlite_read_compatibility_timeout 120)
endif()

add_test(
  NAME differential.read_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/read-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/read-oracle-v1.json"
)
set_tests_properties(
  differential.read_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_test(
  NAME differential.subquery_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/subquery-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/subquery-oracle-v1.json"
)
set_tests_properties(
  differential.subquery_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_test(
  NAME differential.index_range_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/index-range-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/index-range-oracle-v1.json"
)
set_tests_properties(
  differential.index_range_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_test(
  NAME differential.namespace_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/namespace-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/namespace-oracle-v1.json"
)
set_tests_properties(
  differential.namespace_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_test(
  NAME differential.numeric_type_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/numeric-type-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/numeric-type-oracle-v1.json"
)
set_tests_properties(
  differential.numeric_type_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_test(
  NAME differential.conditional_predicate_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/conditional-predicate-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/conditional-predicate-oracle-v1.json"
)
set_tests_properties(
  differential.conditional_predicate_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

add_test(
  NAME differential.in_list_compatibility
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
    ${_modern_sqlite_read_compatibility_parallel_options}
    --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
    --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
    --repository-root "${PROJECT_SOURCE_DIR}"
    --corpus
      "${PROJECT_SOURCE_DIR}/tests/compatibility/in-list-corpus-v1.json"
    --oracle
      "${PROJECT_SOURCE_DIR}/tests/compatibility/in-list-oracle-v1.json"
)
set_tests_properties(
  differential.in_list_compatibility
  PROPERTIES
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    ${_modern_sqlite_read_compatibility_parallel_properties}
    ${_modern_sqlite_sanitizer_serial_properties}
)

get_property(_modern_sqlite_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_modern_sqlite_test_target IN LISTS _modern_sqlite_test_targets)
  get_target_property(
    _modern_sqlite_test_target_type "${_modern_sqlite_test_target}" TYPE
  )
  if(_modern_sqlite_test_target_type STREQUAL "EXECUTABLE")
    target_include_directories(
      "${_modern_sqlite_test_target}" PRIVATE "${PROJECT_SOURCE_DIR}"
    )
  endif()
endforeach()

include("${PROJECT_SOURCE_DIR}/cmake/Verification.cmake")
modern_sqlite_label_shared_verification_tests()
