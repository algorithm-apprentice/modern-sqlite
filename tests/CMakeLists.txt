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

set(_modern_sqlite_unit_discovery_filter)
set(_modern_sqlite_unit_timeout 10)
if(MODERN_SQLITE_ENABLE_ASAN)
  set(_modern_sqlite_unit_timeout 30)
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

function(modern_sqlite_add_registered_test name)
  cmake_parse_arguments(
    ARG
    ""
    "TIMEOUT;WORKING_DIRECTORY"
    "COMMAND;LABELS;EXTRA_PROPERTIES"
    ${ARGN}
  )
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_registered_test(${name}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT ARG_COMMAND OR NOT ARG_LABELS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_registered_test(${name}): COMMAND and LABELS are required"
    )
  endif()
  if(NOT ARG_TIMEOUT)
    set(ARG_TIMEOUT 30)
  endif()

  add_test(NAME "${name}" COMMAND ${ARG_COMMAND})
  set_tests_properties(
    "${name}"
    PROPERTIES
      LABELS "${ARG_LABELS}"
      TIMEOUT "${ARG_TIMEOUT}"
      ${ARG_EXTRA_PROPERTIES}
  )
  if(ARG_WORKING_DIRECTORY)
    set_property(TEST "${name}" PROPERTY WORKING_DIRECTORY "${ARG_WORKING_DIRECTORY}")
  endif()
endfunction()

function(modern_sqlite_add_standalone_test target)
  cmake_parse_arguments(
    ARG
    ""
    "TEST_NAME;TIMEOUT;WORKING_DIRECTORY"
    "SOURCES;INCLUDE_DIRS;LIBS;ARGS;LABELS;EXTRA_PROPERTIES"
    ${ARGN}
  )
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_standalone_test(${target}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT ARG_TEST_NAME OR NOT ARG_SOURCES OR NOT ARG_LIBS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_standalone_test(${target}): TEST_NAME, SOURCES, and LIBS are required"
    )
  endif()
  if(NOT ARG_LABELS)
    set(ARG_LABELS unit)
  endif()
  if(NOT ARG_TIMEOUT)
    set(ARG_TIMEOUT 10)
  endif()

  add_executable("${target}" ${ARG_SOURCES})
  if(ARG_INCLUDE_DIRS)
    target_include_directories("${target}" PRIVATE ${ARG_INCLUDE_DIRS})
  endif()
  target_link_libraries("${target}" PRIVATE ${ARG_LIBS})
  modern_sqlite_set_project_warnings("${target}" PRIVATE)
  modern_sqlite_enable_clang_tidy("${target}")

  set(_working_dir_args)
  if(ARG_WORKING_DIRECTORY)
    set(_working_dir_args WORKING_DIRECTORY "${ARG_WORKING_DIRECTORY}")
  endif()
  modern_sqlite_add_registered_test(
    "${ARG_TEST_NAME}"
    COMMAND "${target}" ${ARG_ARGS}
    LABELS ${ARG_LABELS}
    TIMEOUT "${ARG_TIMEOUT}"
    ${_working_dir_args}
    EXTRA_PROPERTIES ${ARG_EXTRA_PROPERTIES}
  )
endfunction()

function(modern_sqlite_add_gtest_target target)
  cmake_parse_arguments(
    ARG
    ""
    "TIMEOUT"
    "SOURCES;INCLUDE_DIRS;LIBS;DEPS;LABELS"
    ${ARGN}
  )
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_gtest_target(${target}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT ARG_SOURCES OR NOT ARG_LIBS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_gtest_target(${target}): SOURCES and LIBS are required"
    )
  endif()
  if(NOT ARG_LABELS)
    set(ARG_LABELS unit)
  endif()
  if(NOT ARG_TIMEOUT)
    set(ARG_TIMEOUT 10)
  endif()

  add_executable("${target}" ${ARG_SOURCES})
  if(ARG_INCLUDE_DIRS)
    target_include_directories("${target}" PRIVATE ${ARG_INCLUDE_DIRS})
  endif()
  target_link_libraries("${target}" PRIVATE ${ARG_LIBS})
  if(ARG_DEPS)
    add_dependencies("${target}" ${ARG_DEPS})
  endif()
  modern_sqlite_set_project_warnings("${target}" PRIVATE)
  modern_sqlite_enable_clang_tidy("${target}")
  gtest_discover_tests(
    "${target}"
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 30
    PROPERTIES
      LABELS "${ARG_LABELS}"
      TIMEOUT "${ARG_TIMEOUT}"
  )
endfunction()

modern_sqlite_add_standalone_test(
  modern_sqlite_record_codec_allocation_test
  SOURCES unit/format/record_codec_allocation_test.cpp
  LIBS modern_sqlite::storage
  TEST_NAME format.record_codec_allocation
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

modern_sqlite_add_standalone_test(
  modern_sqlite_crash_recovery_test
  SOURCES unit/session/multiprocess_crash_recovery_test.cpp
  LIBS modern_sqlite::modern_sqlite GTest::gtest
  TEST_NAME session.multiprocess_crash_recovery
  ARGS "--worker=$<TARGET_FILE:modern_sqlite_crash_worker>" --gtest_brief=1
  TIMEOUT 120
  EXTRA_PROPERTIES PROCESSORS 4
)
add_dependencies(modern_sqlite_crash_recovery_test modern_sqlite_crash_worker)

modern_sqlite_add_standalone_test(
  modern_sqlite_compiler_continuation_allocation_test
  SOURCES unit/base/compiler_continuation_allocation_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::base
  TEST_NAME base.compiler_continuation_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_sql_value_allocation_test
  SOURCES unit/runtime/sql_value_allocation_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::runtime
  TEST_NAME runtime.sql_value_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_aggregate_function_oom_test
  SOURCES unit/runtime/aggregate_function_oom_test.cpp
  LIBS modern_sqlite::runtime
  TEST_NAME runtime.aggregate_function_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_record_sorter_oom_test
  SOURCES unit/temporary_storage/record_sorter_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::storage
  TEST_NAME temporary_storage.record_sorter_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_record_sorter_allocation_test
  SOURCES unit/temporary_storage/record_sorter_allocation_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::storage
  TEST_NAME temporary_storage.record_sorter_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_bounded_top_n_oom_test
  SOURCES unit/temporary_storage/bounded_top_n_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::storage
  TEST_NAME temporary_storage.bounded_top_n_oom
)
foreach(kind allocation oom)
  modern_sqlite_add_standalone_test(
    modern_sqlite_ephemeral_relation_${kind}_test
    SOURCES unit/temporary_storage/ephemeral_relation_${kind}_test.cpp
    INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
    LIBS modern_sqlite::storage
    TEST_NAME temporary_storage.ephemeral_relation_${kind}
    TIMEOUT 20
  )
endforeach()
foreach(kind allocation oom)
  modern_sqlite_add_standalone_test(
    modern_sqlite_page_bitvec_${kind}_test
    SOURCES unit/storage/page_bitvec_${kind}_test.cpp
    LIBS modern_sqlite::pager
    TEST_NAME storage.page_bitvec_${kind}
  )
endforeach()
modern_sqlite_add_standalone_test(
  modern_sqlite_page_cache_allocation_test
  SOURCES unit/storage/cache/page_cache_allocation_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME storage.page_cache_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_page_cache_oom_test
  SOURCES unit/storage/cache/page_cache_oom_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME storage.page_cache_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_btree_cursor_allocation_test
  SOURCES unit/storage/btree/cursor_allocation_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::storage
  TEST_NAME btree.cursor_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_btree_writer_internal_oom_test
  SOURCES unit/storage/btree/writer_internal_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::storage
  TEST_NAME btree.writer_internal_oom
  TIMEOUT 20
)
modern_sqlite_add_standalone_test(
  modern_sqlite_transaction_coordinator_oom_test
  SOURCES unit/transaction/transaction_coordinator_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::storage
  TEST_NAME transaction.coordinator_oom
  TIMEOUT 20
)

modern_sqlite_add_gtest_target(
  modern_sqlite_read_session_model_test
  SOURCES model/read_session_model_test.cpp
  LIBS modern_sqlite::modern_sqlite GTest::gtest_main
  LABELS model
  TIMEOUT 10
)
modern_sqlite_add_gtest_target(
  modern_sqlite_write_session_model_test
  SOURCES model/write_session_model_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::modern_sqlite GTest::gtest_main
  LABELS model
  TIMEOUT 20
)
modern_sqlite_add_gtest_target(
  modern_sqlite_write_session_crash_test
  SOURCES
    compatibility/write_session_crash_harness.cpp
    compatibility/write_session_crash_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::modern_sqlite GTest::gtest_main
  LABELS compatibility
  TIMEOUT 30
)

modern_sqlite_add_standalone_test(
  modern_sqlite_read_fuzz_smoke_test
  SOURCES fuzz/database_image_fuzz.cpp fuzz/read_fuzz_smoke_test.cpp fuzz/read_sql_fuzz.cpp
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME fuzz.read_smoke
  ARGS
    "${PROJECT_SOURCE_DIR}/tests/fixtures/read_compatibility/sqlite-3.54.0-read-compatibility.db"
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/read_sql"
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/read_database"
    "${PROJECT_SOURCE_DIR}/tests/fixtures/joined_index/sqlite-3.54.0-joined-index.db"
  LABELS fuzz
  TIMEOUT ${_modern_sqlite_unit_timeout}
)
modern_sqlite_add_standalone_test(
  modern_sqlite_write_fuzz_smoke_test
  SOURCES fuzz/write_database_image_fuzz.cpp fuzz/write_sql_fuzz.cpp fuzz/write_fuzz_smoke_test.cpp
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME fuzz.write_smoke
  ARGS
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/write_sql"
    "${PROJECT_SOURCE_DIR}/tests/fuzz/corpus/write_database"
    "${PROJECT_SOURCE_DIR}/tests/fixtures/read_compatibility/sqlite-3.54.0-read-compatibility.db"
  LABELS fuzz
  TIMEOUT 60
)
modern_sqlite_add_standalone_test(
  modern_sqlite_binary_formats_fuzz_smoke_test
  SOURCES
    fuzz/wal_frame_fuzz.cpp
    fuzz/jsonb_fuzz.cpp
    fuzz/fts5_deserialize_fuzz.cpp
    fuzz/binary_formats_fuzz_smoke_test.cpp
  LIBS modern_sqlite::c_api modern_sqlite::modern_sqlite
  TEST_NAME fuzz.binary_formats_smoke
  LABELS fuzz
  TIMEOUT 60
)
modern_sqlite_add_standalone_test(
  modern_sqlite_jsonb_fts5_oom_test
  SOURCES unit/runtime/jsonb_fts5_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME runtime.jsonb_fts5_oom
  TIMEOUT 60
)
modern_sqlite_add_standalone_test(
  modern_sqlite_wal_mvcc_vacuum_oom_test
  SOURCES unit/session/wal_mvcc_vacuum_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME session.wal_mvcc_vacuum_oom
  TIMEOUT 120
)
modern_sqlite_add_standalone_test(
  modern_sqlite_c_api_oom_test
  SOURCES unit/api/c_api_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::c_api
  TEST_NAME api.c_api_oom
  TIMEOUT 60
)
modern_sqlite_add_standalone_test(
  modern_sqlite_bytecode_allocation_test
  SOURCES unit/bytecode/program_allocation_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
  LIBS modern_sqlite::bytecode
  TEST_NAME bytecode.program_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_journal_allocation_test
  SOURCES unit/storage/journal/journal_allocation_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME journal.allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_journal_oom_test
  SOURCES unit/storage/journal/journal_oom_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME journal.oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_rollback_journal_allocation_test
  SOURCES unit/storage/journal/rollback_journal_allocation_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME journal.rollback_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_write_pager_allocation_test
  SOURCES unit/pager/write_pager_allocation_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME pager.write_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_write_pager_oom_test
  SOURCES unit/pager/write_pager_oom_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME pager.write_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_rollback_journal_oom_test
  SOURCES unit/storage/journal/rollback_journal_oom_test.cpp
  LIBS modern_sqlite::pager
  TEST_NAME journal.rollback_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_binder_oom_test
  SOURCES unit/binder/bound_select_oom_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME binder.bound_select_oom
  TIMEOUT ${_modern_sqlite_unit_timeout}
)
modern_sqlite_add_standalone_test(
  modern_sqlite_binder_allocation_test
  SOURCES unit/binder/bound_select_allocation_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME binder.bound_select_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_logical_plan_oom_test
  SOURCES unit/planner/logical_plan_oom_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME planner.logical_plan_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_logical_plan_allocation_test
  SOURCES unit/planner/logical_plan_allocation_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME planner.logical_plan_allocation
)

find_package(Threads REQUIRED)

modern_sqlite_add_standalone_test(
  modern_sqlite_optimizer_oom_test
  SOURCES unit/optimizer/physical_plan_oom_test.cpp
  LIBS modern_sqlite::planner Threads::Threads
  TEST_NAME optimizer.physical_plan_oom
  TIMEOUT ${_modern_sqlite_unit_timeout}
  EXTRA_PROPERTIES PROCESSORS 2
)
modern_sqlite_add_registered_test(
  optimizer.physical_plan_oom_thread_domains
  COMMAND modern_sqlite_optimizer_oom_test --verify-thread-domains
  LABELS unit
  TIMEOUT ${_modern_sqlite_unit_timeout}
  EXTRA_PROPERTIES PROCESSORS 2
)

modern_sqlite_add_standalone_test(
  modern_sqlite_optimizer_allocation_test
  SOURCES unit/optimizer/physical_plan_allocation_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME optimizer.physical_plan_allocation
)

modern_sqlite_add_standalone_test(
  modern_sqlite_plan_lowering_oom_test
  SOURCES unit/lowering/plan_lowering_oom_test.cpp
  LIBS modern_sqlite::lowering Threads::Threads
  TEST_NAME lowering.plan_lowering_oom
  TIMEOUT ${_modern_sqlite_unit_timeout}
  EXTRA_PROPERTIES PROCESSORS 2
)
modern_sqlite_add_registered_test(
  lowering.plan_lowering_oom_thread_domains
  COMMAND modern_sqlite_plan_lowering_oom_test --verify-thread-domains
  LABELS unit
  TIMEOUT ${_modern_sqlite_unit_timeout}
  EXTRA_PROPERTIES PROCESSORS 2
)

modern_sqlite_add_standalone_test(
  modern_sqlite_plan_lowering_allocation_test
  SOURCES unit/lowering/plan_lowering_allocation_test.cpp
  LIBS modern_sqlite::lowering
  TEST_NAME lowering.plan_lowering_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_vm_oom_test
  SOURCES unit/vm/vm_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::vm
  TEST_NAME vm.oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_vm_allocation_test
  SOURCES unit/vm/vm_allocation_test.cpp
  LIBS modern_sqlite::vm
  TEST_NAME vm.allocation
)

add_executable(
  modern_sqlite_read_session_oom_test
  unit/session/read_session_oom_test.cpp
)

modern_sqlite_add_standalone_test(
  modern_sqlite_write_session_oom_test
  SOURCES unit/session/write_session_oom_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME session.write_session_oom
  TIMEOUT ${_modern_sqlite_unit_timeout}
)
modern_sqlite_add_standalone_test(
  modern_sqlite_write_session_allocation_test
  SOURCES unit/session/write_session_allocation_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src"
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME session.write_session_allocation
)

modern_sqlite_add_standalone_test(
  modern_sqlite_read_session_allocation_test
  SOURCES unit/session/read_session_allocation_test.cpp
  LIBS modern_sqlite::modern_sqlite
  TEST_NAME session.read_session_allocation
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
    PROPERTIES LABELS unit TIMEOUT ${_modern_sqlite_unit_timeout} RESOURCE_LOCK session_read_oom_databases)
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
      PROPERTIES LABELS unit TIMEOUT ${_modern_sqlite_unit_timeout} RESOURCE_LOCK session_read_oom_databases)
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
        PROPERTIES LABELS unit TIMEOUT ${_modern_sqlite_unit_timeout})
    endforeach()
  else()
    add_test(
      NAME session.read_session_oom.${consumer_case}
      COMMAND modern_sqlite_read_session_oom_test
        --temporary-consumer "${consumer_case}"
    )
    set_tests_properties(session.read_session_oom.${consumer_case}
      PROPERTIES LABELS unit TIMEOUT ${_modern_sqlite_unit_timeout})
  endif()
endforeach()
modern_sqlite_add_registered_test(
  session.read_session_oom.invalid_selector
  COMMAND modern_sqlite_read_session_oom_test --temporary-consumer unknown
  LABELS unit TIMEOUT 10 EXTRA_PROPERTIES WILL_FAIL TRUE
)
modern_sqlite_add_registered_test(
  session.read_session_oom.invalid_prepare_selector
  COMMAND modern_sqlite_read_session_oom_test --prepare-consumer unknown
  LABELS unit TIMEOUT 10 EXTRA_PROPERTIES WILL_FAIL TRUE
)
modern_sqlite_add_registered_test(
  session.read_session_oom.invalid_partition
  COMMAND modern_sqlite_read_session_oom_test
    --temporary-consumer natural_right_demand_one --allocation-partition 4
  LABELS unit TIMEOUT 10 EXTRA_PROPERTIES WILL_FAIL TRUE
)
modern_sqlite_add_registered_test(
  session.read_session_oom.invalid_combined_partition
  COMMAND modern_sqlite_read_session_oom_test --allocation-partition 4
  LABELS unit TIMEOUT 10 EXTRA_PROPERTIES WILL_FAIL TRUE
)

modern_sqlite_add_standalone_test(
  modern_sqlite_storage_inspector_oom_test
  SOURCES unit/diagnostics/storage_inspector_oom_test.cpp
  LIBS modern_sqlite::diagnostics
  TEST_NAME diagnostics.storage_inspector_oom
)
modern_sqlite_add_standalone_test(
  modern_sqlite_lexer_allocation_test
  SOURCES unit/syntax/lexer_allocation_test.cpp
  LIBS modern_sqlite::syntax
  TEST_NAME syntax.lexer_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_catalog_allocation_test
  SOURCES unit/catalog/catalog_allocation_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME catalog.lookup_allocation
)
modern_sqlite_add_standalone_test(
  modern_sqlite_catalog_loader_oom_test
  SOURCES unit/catalog/catalog_loader_oom_test.cpp
  LIBS modern_sqlite::planner
  TEST_NAME catalog.loader_oom
)

if(UNIX)
  modern_sqlite_add_gtest_target(
    modern_sqlite_posix_tests
    SOURCES platform/posix_vfs_test.cpp
    LIBS modern_sqlite::platform GTest::gtest_main
    LABELS platform
  )
endif()

modern_sqlite_add_gtest_target(
  modern_sqlite_instrumentation_tests
  SOURCES unit/instrumentation/counters_test.cpp
  LIBS modern_sqlite::instrumentation GTest::gtest_main
)
modern_sqlite_add_gtest_target(
  modern_sqlite_instrumentation_disabled_tests
  SOURCES unit/instrumentation/disabled_test.cpp
  INCLUDE_DIRS "${PROJECT_SOURCE_DIR}/include"
  LIBS modern_sqlite_project_options GTest::gtest_main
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
function(modern_sqlite_add_c11_smoke_test target)
  cmake_parse_arguments(ARG "ALWAYS_CXX_LINKER;COPY_SHARED_DLL" "LIB;TEST_NAME" "" ${ARGN})
  add_executable("${target}" unit/api/c_api_smoke_test.c)
  target_link_libraries("${target}" PRIVATE "${ARG_LIB}")
  set_target_properties(
    "${target}"
    PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
  )
  if(ARG_ALWAYS_CXX_LINKER
     OR MODERN_SQLITE_ENABLE_ASAN
     OR MODERN_SQLITE_ENABLE_UBSAN
     OR MODERN_SQLITE_ENABLE_TSAN
     OR MODERN_SQLITE_ENABLE_COVERAGE)
    set_target_properties("${target}" PROPERTIES LINKER_LANGUAGE CXX)
  endif()
  if(MSVC)
    target_compile_options("${target}" PRIVATE /W4 /WX)
  else()
    target_compile_options("${target}" PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
  if(ARG_COPY_SHARED_DLL AND WIN32)
    add_custom_command(
      TARGET "${target}"
      POST_BUILD
      COMMAND
        "${CMAKE_COMMAND}" -E copy_if_different
        "$<TARGET_FILE:${ARG_LIB}>"
        "$<TARGET_FILE_DIR:${target}>"
    )
  endif()
  modern_sqlite_enable_sanitizers("${target}")
  modern_sqlite_add_registered_test(
    "${ARG_TEST_NAME}"
    COMMAND "${target}"
    LABELS unit
    TIMEOUT 10
  )
endfunction()

modern_sqlite_add_c11_smoke_test(
  modern_sqlite_c_api_c11_smoke_test
  LIB modern_sqlite::c_api
  TEST_NAME api.c_api_c11_smoke
  ALWAYS_CXX_LINKER
)

if(MODERN_SQLITE_BUILD_SHARED_C_API)
  modern_sqlite_add_c11_smoke_test(
    modern_sqlite_c_api_shared_test
    LIB modern_sqlite::c_api_shared
    TEST_NAME api.c_api_shared_c11_smoke
    COPY_SHARED_DLL
  )
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    modern_sqlite_add_registered_test(
      api.c_api_shared_symbol_exports
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tools/check_shared_exports.py"
        "$<TARGET_FILE:modern_sqlite_c_api_shared>"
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

function(modern_sqlite_add_python_unittest name)
  cmake_parse_arguments(ARG "" "TIMEOUT" "LABELS;ARGS" ${ARGN})
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_python_unittest(${name}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT ARG_TIMEOUT)
    set(ARG_TIMEOUT 30)
  endif()
  modern_sqlite_add_registered_test(
    "${name}"
    COMMAND "${Python3_EXECUTABLE}" -m unittest ${ARG_ARGS}
    LABELS ${ARG_LABELS}
    TIMEOUT "${ARG_TIMEOUT}"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endfunction()

function(modern_sqlite_add_baseline_validation_test name)
  cmake_parse_arguments(
    ARG
    ""
    "TOOL;WORKLOADS;BASELINE;IF_EXISTS;TIMEOUT"
    ""
    ${ARGN}
  )
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_baseline_validation_test(${name}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(ARG_IF_EXISTS AND NOT EXISTS "${PROJECT_SOURCE_DIR}/${ARG_IF_EXISTS}")
    return()
  endif()
  if(NOT ARG_TIMEOUT)
    set(ARG_TIMEOUT 30)
  endif()
  set(_cmd
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tools/${ARG_TOOL}"
    validate-historical-baseline
    --repository-root "${PROJECT_SOURCE_DIR}"
  )
  if(ARG_WORKLOADS)
    list(APPEND _cmd --workloads "${PROJECT_SOURCE_DIR}/tests/performance/${ARG_WORKLOADS}")
  endif()
  list(APPEND _cmd --baseline "${PROJECT_SOURCE_DIR}/benchmarks/${ARG_BASELINE}")
  modern_sqlite_add_registered_test(
    "${name}"
    COMMAND ${_cmd}
    LABELS performance
    TIMEOUT "${ARG_TIMEOUT}"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endfunction()

function(modern_sqlite_add_benchmark_cli_test name)
  cmake_parse_arguments(
    ARG
    ""
    "SCRIPT;TIMING_TARGET;DIAGNOSTIC_TARGET;WORKLOADS;IF_EXISTS"
    ""
    ${ARGN}
  )
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_benchmark_cli_test(${name}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT TARGET "${ARG_TIMING_TARGET}" OR NOT TARGET "${ARG_DIAGNOSTIC_TARGET}")
    return()
  endif()
  if(ARG_IF_EXISTS AND NOT EXISTS "${PROJECT_SOURCE_DIR}/${ARG_IF_EXISTS}")
    return()
  endif()
  modern_sqlite_add_registered_test(
    "${name}"
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/${ARG_SCRIPT}"
      --timing-binary "$<TARGET_FILE:${ARG_TIMING_TARGET}>"
      --diagnostic-binary "$<TARGET_FILE:${ARG_DIAGNOSTIC_TARGET}>"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --workloads "${PROJECT_SOURCE_DIR}/tests/performance/${ARG_WORKLOADS}"
    LABELS performance
    TIMEOUT 300
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endfunction()

function(modern_sqlite_add_fixture_regeneration_test name)
  cmake_parse_arguments(ARG "" "SCRIPT;WORKLOADS" "" ${ARGN})
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "modern_sqlite_add_fixture_regeneration_test(${name}): unexpected arguments: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  set(_cmd
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/performance/${ARG_SCRIPT}"
    --repository-root "${PROJECT_SOURCE_DIR}"
  )
  if(ARG_WORKLOADS)
    list(APPEND _cmd --workloads "${PROJECT_SOURCE_DIR}/tests/performance/${ARG_WORKLOADS}")
  endif()
  list(APPEND _cmd
    --profile "${PROJECT_SOURCE_DIR}/tests/compatibility/sqlite-oracle-profile-v1.json"
    --sqlite-library "$<TARGET_FILE:modern_sqlite_benchmark_sqlite_shared>"
    --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
    --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
  )
  modern_sqlite_add_registered_test(
    "${name}"
    COMMAND ${_cmd}
    LABELS performance
    TIMEOUT 300
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endfunction()

modern_sqlite_add_python_unittest(
  performance.read_performance_tool
  LABELS performance
  ARGS discover -s tests/performance -p "read_performance_tool_test.py"
)
modern_sqlite_add_python_unittest(
  performance.write_performance_tool
  LABELS performance
  ARGS tests/performance/write_performance_tool_test.py
)
foreach(_perf_tool IN ITEMS
    index
    order_by
    distinct_compound
    aggregate
    in
    preparation)
  modern_sqlite_add_python_unittest(
    "performance.${_perf_tool}_performance_tool"
    LABELS performance
    ARGS "tests.performance.${_perf_tool}_performance_tool_test"
  )
endforeach()
modern_sqlite_add_python_unittest(
  performance.native_parser_adapter
  LABELS performance
  TIMEOUT 10
  ARGS tests.performance.native_parser_adapter_test
)
if(MODERN_SQLITE_BUILD_BENCHMARKS)
  modern_sqlite_add_registered_test(
    performance.preparation_benchmark_contract
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/performance/preparation_benchmark_test.py"
      --timing "$<TARGET_FILE:modern_sqlite_preparation_benchmark>"
      --diagnostics "$<TARGET_FILE:modern_sqlite_preparation_diagnostics>"
      --database "${PROJECT_SOURCE_DIR}/tests/fixtures/order_by_performance/ordered.db"
    LABELS performance
    TIMEOUT 60
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()

modern_sqlite_add_baseline_validation_test(
  performance.preparation_baseline_validation
  TOOL preparation_performance.py
  BASELINE preparation-baseline-v1.json
  IF_EXISTS benchmarks/preparation-baseline-v1.json
)
modern_sqlite_add_baseline_validation_test(
  performance.cached_schema_preparation_validation
  TOOL preparation_performance.py
  BASELINE cached-schema-preparation-v1.json
)
modern_sqlite_add_baseline_validation_test(
  performance.preparation_closure_validation
  TOOL preparation_performance.py
  BASELINE preparation-closure-v1.json
)
modern_sqlite_add_baseline_validation_test(
  performance.aggregate_baseline_validation
  TOOL aggregate_performance.py
  WORKLOADS aggregate-workloads-v1.json
  BASELINE aggregate-baseline-v1
)
modern_sqlite_add_baseline_validation_test(
  performance.read_baseline_validation
  TOOL read_performance.py
  WORKLOADS read-workloads-v1.json
  BASELINE read-baseline-v1
  IF_EXISTS benchmarks/read-baseline-v1/aggregate.json
)
modern_sqlite_add_baseline_validation_test(
  performance.index_baseline_validation
  TOOL index_performance.py
  WORKLOADS index-workloads-v1.json
  BASELINE index-baseline-v1
  IF_EXISTS benchmarks/index-baseline-v1/aggregate.json
)
modern_sqlite_add_baseline_validation_test(
  performance.order_by_baseline_validation
  TOOL order_by_performance.py
  WORKLOADS order-by-workloads-v1.json
  BASELINE order-by-baseline-v1
)
modern_sqlite_add_baseline_validation_test(
  performance.in_baseline_validation
  TOOL in_performance.py
  WORKLOADS in-workloads-v1.json
  BASELINE in-baseline-v1
)
modern_sqlite_add_baseline_validation_test(
  performance.distinct_compound_baseline_validation
  TOOL distinct_compound_performance.py
  WORKLOADS distinct-compound-workloads-v1.json
  BASELINE distinct-compound-baseline-v1
)

if(TARGET modern_sqlite_benchmark_sqlite)
  modern_sqlite_add_standalone_test(
    modern_sqlite_write_pager_sqlite_compatibility
    SOURCES compatibility/write_pager_sqlite_compatibility.cpp
    LIBS modern_sqlite::modern_sqlite modern_sqlite_benchmark_sqlite
    TEST_NAME compatibility.write_pager_sqlite
    LABELS compatibility
    TIMEOUT 30
  )

  modern_sqlite_add_standalone_test(
    modern_sqlite_btree_writer_sqlite_compatibility
    SOURCES
      compatibility/btree_writer_crash_compatibility.cpp
      compatibility/btree_writer_sqlite_compatibility.cpp
    INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
    LIBS modern_sqlite::modern_sqlite modern_sqlite_benchmark_sqlite
    TEST_NAME compatibility.btree_writer_sqlite
    LABELS compatibility
    TIMEOUT 30
  )
  if(WIN32)
    set_tests_properties(compatibility.btree_writer_sqlite PROPERTIES PROCESSORS 8)
    modern_sqlite_add_gtest_target(
      modern_sqlite_btree_writer_process_tests
      SOURCES compatibility/btree_writer_process_test.cpp
      INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
      LIBS modern_sqlite::modern_sqlite GTest::gtest
      DEPS modern_sqlite_btree_writer_sqlite_compatibility
    )
  endif()

  modern_sqlite_add_standalone_test(
    modern_sqlite_transaction_sqlite_compatibility
    SOURCES compatibility/transaction_sqlite_compatibility.cpp
    INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
    LIBS modern_sqlite::modern_sqlite modern_sqlite_benchmark_sqlite
    TEST_NAME compatibility.transaction_sqlite
    LABELS compatibility
    TIMEOUT 30
  )

  modern_sqlite_add_standalone_test(
    modern_sqlite_write_session_sqlite_compatibility
    SOURCES
      compatibility/write_session_crash_harness.cpp
      compatibility/write_session_sqlite_compatibility_support.cpp
      compatibility/write_session_sqlite_compatibility_core.cpp
      compatibility/write_session_sqlite_compatibility_dml.cpp
      compatibility/write_session_sqlite_compatibility_ddl.cpp
      compatibility/write_session_sqlite_compatibility.cpp
    INCLUDE_DIRS "${PROJECT_SOURCE_DIR}"
    LIBS modern_sqlite::modern_sqlite modern_sqlite_benchmark_sqlite
    TEST_NAME compatibility.write_session_sqlite
    LABELS compatibility
    TIMEOUT 90
  )
  modern_sqlite_add_registered_test(
    compatibility.write_session_sqlite_invalid_case
    COMMAND modern_sqlite_write_session_sqlite_compatibility --case missing-case
    LABELS compatibility
    TIMEOUT 30
    EXTRA_PROPERTIES WILL_FAIL TRUE
  )
  modern_sqlite_add_registered_test(
    compatibility.write_session_sqlite_page_case
    COMMAND modern_sqlite_write_session_sqlite_compatibility --case page-size-512
    LABELS compatibility
    TIMEOUT 30
  )
  modern_sqlite_add_registered_test(
    compatibility.write_session_sqlite_crash_case
    COMMAND
      modern_sqlite_write_session_sqlite_compatibility
      --case implicit-insert --cut 1 --durability volatile
    LABELS compatibility
    TIMEOUT 30
  )

  modern_sqlite_add_standalone_test(
    modern_sqlite_rollback_journal_fixture
    SOURCES compatibility/rollback_journal_fixture.cpp
    LIBS modern_sqlite_benchmark_sqlite modern_sqlite_project_options
    TEST_NAME compatibility.rollback_journal_fixture_regeneration
    ARGS --verify "${PROJECT_SOURCE_DIR}/tests/fixtures/rollback_journal"
    LABELS compatibility
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
endif()

if(TARGET modern_sqlite_read_benchmark AND
   TARGET modern_sqlite_read_diagnostics AND
   TARGET modern_sqlite_write_benchmark AND
   TARGET modern_sqlite_write_diagnostics)
  modern_sqlite_add_benchmark_cli_test(
    performance.read_benchmark_cli
    SCRIPT read_benchmark_cli_test.py
    TIMING_TARGET modern_sqlite_read_benchmark
    DIAGNOSTIC_TARGET modern_sqlite_read_diagnostics
    WORKLOADS read-workloads-v1.json
  )
  modern_sqlite_add_benchmark_cli_test(
    performance.index_benchmark_cli
    SCRIPT index_benchmark_cli_test.py
    TIMING_TARGET modern_sqlite_index_benchmark
    DIAGNOSTIC_TARGET modern_sqlite_index_diagnostics
    WORKLOADS index-workloads-v1.json
    IF_EXISTS tests/fixtures/index_performance/indexed.db
  )
  modern_sqlite_add_benchmark_cli_test(
    performance.order_by_benchmark_cli
    SCRIPT order_by_benchmark_cli_test.py
    TIMING_TARGET modern_sqlite_order_by_benchmark
    DIAGNOSTIC_TARGET modern_sqlite_order_by_diagnostics
    WORKLOADS order-by-workloads-v1.json
    IF_EXISTS tests/fixtures/index_performance/indexed.db
  )
  modern_sqlite_add_benchmark_cli_test(
    performance.distinct_compound_benchmark_cli
    SCRIPT distinct_compound_benchmark_cli_test.py
    TIMING_TARGET modern_sqlite_distinct_compound_benchmark
    DIAGNOSTIC_TARGET modern_sqlite_distinct_compound_diagnostics
    WORKLOADS distinct-compound-workloads-v1.json
    IF_EXISTS tests/fixtures/order_by_performance/ordered.db
  )
  modern_sqlite_add_benchmark_cli_test(
    performance.in_benchmark_cli
    SCRIPT in_benchmark_cli_test.py
    TIMING_TARGET modern_sqlite_order_by_benchmark
    DIAGNOSTIC_TARGET modern_sqlite_order_by_diagnostics
    WORKLOADS in-workloads-v1.json
    IF_EXISTS tests/fixtures/order_by_performance/ordered.db
  )
  modern_sqlite_add_benchmark_cli_test(
    performance.aggregate_benchmark_cli
    SCRIPT aggregate_benchmark_cli_test.py
    TIMING_TARGET modern_sqlite_aggregate_benchmark
    DIAGNOSTIC_TARGET modern_sqlite_aggregate_diagnostics
    WORKLOADS aggregate-workloads-v1.json
  )

  set(_modern_sqlite_write_bench_common_args
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/performance/write_benchmark_cli_test.py"
    --binary "${PROJECT_BINARY_DIR}/modern_sqlite_write_benchmark"
    --diagnostic-binary "${PROJECT_BINARY_DIR}/modern_sqlite_write_diagnostics"
    --schema-fixture "${PROJECT_SOURCE_DIR}/tests/fixtures/write_performance/schema.db"
    --populated-fixture "${PROJECT_SOURCE_DIR}/tests/fixtures/write_performance/populated.db"
    --workloads "${PROJECT_SOURCE_DIR}/tests/performance/write-workloads-v2.json"
  )
  modern_sqlite_add_registered_test(
    performance.write_benchmark_cli
    COMMAND ${_modern_sqlite_write_bench_common_args} --suite smoke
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
        modern_sqlite_add_registered_test(
          "performance.write_benchmark_diagnostic_${write_engine}_${write_profile_id}_${write_case_id}"
          COMMAND
            ${_modern_sqlite_write_bench_common_args}
            --suite diagnostic
            --engine "${write_engine}"
            --profile "${write_profile}"
            --case "${write_case}"
          LABELS performance
          TIMEOUT 630
          WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
      endforeach()
    endforeach()
  endforeach()

  modern_sqlite_add_fixture_regeneration_test(
    performance.read_fixture_regeneration
    SCRIPT read_fixture_regeneration_test.py
    WORKLOADS read-workloads-v1.json
  )
  modern_sqlite_add_fixture_regeneration_test(
    performance.index_fixture_regeneration
    SCRIPT index_fixture_regeneration_test.py
  )
  modern_sqlite_add_fixture_regeneration_test(
    performance.order_by_fixture_regeneration
    SCRIPT order_by_fixture_regeneration_test.py
  )
  modern_sqlite_add_fixture_regeneration_test(
    performance.write_fixture_regeneration
    SCRIPT write_fixture_regeneration_test.py
    WORKLOADS write-workloads-v1.json
  )
endif()

modern_sqlite_add_baseline_validation_test(
  performance.write_baseline_historical_validation
  TOOL write_performance_v2.py
  WORKLOADS write-workloads-v1.json
  BASELINE write-baseline-v1
  IF_EXISTS benchmarks/write-baseline-v1/run-manifest.json
  TIMEOUT 60
)
modern_sqlite_add_baseline_validation_test(
  performance.write_baseline_validation_v2
  TOOL write_performance_v2.py
  WORKLOADS write-workloads-v2.json
  BASELINE write-baseline-v2
  IF_EXISTS benchmarks/write-baseline-v2/run-manifest.json
  TIMEOUT 60
)

modern_sqlite_add_python_unittest(
  project.graph
  LABELS project
  TIMEOUT 60
  ARGS discover -s tests/project -p "test_*.py"
)

modern_sqlite_add_registered_test(
  cmake.no_tests_is_error
  COMMAND
    "${CMAKE_CTEST_COMMAND}"
    --test-dir "${PROJECT_BINARY_DIR}"
    --label-regex modern_sqlite_intentionally_missing_label
    --no-tests=error
  LABELS cmake
  TIMEOUT 10
  EXTRA_PROPERTIES WILL_FAIL TRUE
)
foreach(_scope_entry IN ITEMS clang_tidy_scope:clang-tidy-scope sanitizer_scope:sanitizer-scope)
  string(REPLACE ":" ";" _scope_parts "${_scope_entry}")
  list(GET _scope_parts 0 _scope_name)
  list(GET _scope_parts 1 _scope_build_dir)
  modern_sqlite_add_registered_test(
    "cmake.${_scope_name}"
    COMMAND
      "${CMAKE_COMMAND}"
      -S "${PROJECT_SOURCE_DIR}/tests/cmake/${_scope_name}"
      -B "${PROJECT_BINARY_DIR}/tests/${_scope_build_dir}"
      "-DMODERN_SQLITE_REPOSITORY_ROOT=${PROJECT_SOURCE_DIR}"
    LABELS cmake
    TIMEOUT 30
  )
endforeach()

modern_sqlite_add_python_unittest(
  tools.changed_clang_tidy_scope
  LABELS tools
  TIMEOUT 10
  ARGS -v tests.tools.run_changed_clang_tidy_test.ProductionSourceScopeTest
)
if(UNIX)
  foreach(analysis_suite IN ITEMS Execution Reuse Dependency)
    string(TOLOWER "${analysis_suite}" analysis_suffix)
    modern_sqlite_add_python_unittest(
      "tools.changed_clang_tidy_${analysis_suffix}"
      LABELS tools
      ARGS -v "tests.tools.run_changed_clang_tidy_test.ReportedAnalysis${analysis_suite}Test"
    )
  endforeach()
endif()
modern_sqlite_add_python_unittest(
  tools.ci_workflow_policy
  LABELS tools
  ARGS tests/tools/ci_workflow_policy_test.py
)
modern_sqlite_add_python_unittest(
  tools.verification
  LABELS tools
  ARGS tests/tools/verification_test.py
)
foreach(fast_local_suite IN ITEMS Execution Protocol Process Evidence)
  string(TOLOWER "${fast_local_suite}" fast_local_suffix)
  modern_sqlite_add_python_unittest(
    "tools.fast_local_${fast_local_suffix}"
    LABELS tools
    ARGS "tests.tools.fast_tests_test.FastLocal${fast_local_suite}Test"
  )
endforeach()
modern_sqlite_add_python_unittest(
  tools.report_coverage
  LABELS tools
  TIMEOUT 15
  ARGS tests/tools/report_coverage_test.py
)

modern_sqlite_add_registered_test(
  cli.storage_inspector
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/storage_inspector_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_inspect>"
    --fixture
      "${PROJECT_SOURCE_DIR}/tests/fixtures/storage_diagnostics/sqlite-3.54.0-storage.db"
    --golden
      "${PROJECT_SOURCE_DIR}/tests/golden/storage_inspector.json"
  LABELS cli
  TIMEOUT 10
)

set(_modern_sqlite_cli_shell_timeout 15)
set(_modern_sqlite_pgo_trainer_timeout 60)
if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
  set(_modern_sqlite_cli_shell_timeout 60)
  set(_modern_sqlite_pgo_trainer_timeout 120)
endif()
modern_sqlite_add_registered_test(
  cli.modern_sqlite_shell
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/modern_sqlite_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_cli>"
  LABELS cli
  TIMEOUT ${_modern_sqlite_cli_shell_timeout}
)
modern_sqlite_add_registered_test(
  cli.pgo_trainer
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/pgo_trainer_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_pgo_trainer>"
  LABELS cli
  TIMEOUT ${_modern_sqlite_pgo_trainer_timeout}
)
modern_sqlite_add_registered_test(
  cli.read_trace
  COMMAND
    "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/cli/read_trace_cli_test.py"
    --binary "$<TARGET_FILE:modern_sqlite_read_trace>"
    --fixture
      "${PROJECT_SOURCE_DIR}/tests/fixtures/session/sqlite-3.54.0-session-v1.db"
  LABELS cli
  TIMEOUT 10
)

set(_modern_sqlite_read_compatibility_import_options "")
if(WIN32)
  set(_modern_sqlite_read_compatibility_import_options -X importtime)
endif()
modern_sqlite_add_registered_test(
  differential.read_compatibility_tool
  COMMAND
    "${Python3_EXECUTABLE}"
    ${_modern_sqlite_read_compatibility_import_options}
    -m unittest -v tests/differential/read_compatibility_tool_test.py
  LABELS differential
  TIMEOUT 10
  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  EXTRA_PROPERTIES PROCESSORS 2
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

# Pairs of <test_id>:<file_stem> (read keeps historical oracle test name sqlite_oracle_regeneration).
set(_modern_sqlite_differential_corpora
  read:read
  subquery:subquery
  index_range:index-range
  namespace:namespace
  numeric_type:numeric-type
  conditional_predicate:conditional-predicate
  in_list:in-list
)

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
  modern_sqlite_add_registered_test(
    differential.sqlite_oracle
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_test.py"
      --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
      --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
      --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
    LABELS differential
    TIMEOUT 30
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  foreach(_corpus_entry IN LISTS _modern_sqlite_differential_corpora)
    string(REPLACE ":" ";" _corpus_parts "${_corpus_entry}")
    list(GET _corpus_parts 0 _corpus_id)
    list(GET _corpus_parts 1 _corpus_stem)
    if(_corpus_id STREQUAL "read")
      set(_oracle_test_name differential.sqlite_oracle_regeneration)
    else()
      set(_oracle_test_name "differential.${_corpus_id}_oracle_regeneration")
    endif()
    modern_sqlite_add_registered_test(
      "${_oracle_test_name}"
      COMMAND
        "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/differential/sqlite_oracle_regeneration_test.py"
        --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
        --repository-root "${PROJECT_SOURCE_DIR}"
        --corpus "${PROJECT_SOURCE_DIR}/tests/compatibility/${_corpus_stem}-corpus-v1.json"
        --oracle "${PROJECT_SOURCE_DIR}/tests/compatibility/${_corpus_stem}-oracle-v1.json"
        --sqlite-library "${MODERN_SQLITE_PINNED_SQLITE_LIBRARY}"
        --sqlite-c "${MODERN_SQLITE_PINNED_SQLITE_C}"
        --sqlite-h "${MODERN_SQLITE_PINNED_SQLITE_H}"
        --sqlite-compiler-profile "${_modern_sqlite_oracle_compiler_profile}"
      LABELS differential
      TIMEOUT 30
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
  endforeach()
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

foreach(_corpus_entry IN LISTS _modern_sqlite_differential_corpora)
  string(REPLACE ":" ";" _corpus_parts "${_corpus_entry}")
  list(GET _corpus_parts 0 _corpus_id)
  list(GET _corpus_parts 1 _corpus_stem)
  modern_sqlite_add_registered_test(
    "differential.${_corpus_id}_compatibility"
    COMMAND
      "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/differential/read_compatibility_test.py"
      ${_modern_sqlite_read_compatibility_parallel_options}
      --tool "${PROJECT_SOURCE_DIR}/tools/read_compatibility.py"
      --runner "$<TARGET_FILE:modern_sqlite_read_trace>"
      --repository-root "${PROJECT_SOURCE_DIR}"
      --corpus "${PROJECT_SOURCE_DIR}/tests/compatibility/${_corpus_stem}-corpus-v1.json"
      --oracle "${PROJECT_SOURCE_DIR}/tests/compatibility/${_corpus_stem}-oracle-v1.json"
    LABELS differential
    TIMEOUT ${_modern_sqlite_read_compatibility_timeout}
    EXTRA_PROPERTIES ${_modern_sqlite_read_compatibility_parallel_properties}
  )
endforeach()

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
