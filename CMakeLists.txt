cmake_minimum_required(VERSION 3.25)

project(
  modern_sqlite
  VERSION 1.7.0
  DESCRIPTION "A ground-up C++23 reimplementation of SQLite"
  LANGUAGES CXX
)

set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
  # Keep CMake's transitive C++23 selection on the C++23-only compiler dialect.
  set(CMAKE_CXX23_STANDARD_COMPILE_OPTION "-std:c++23preview")
  set(CMAKE_CXX23_EXTENSION_COMPILE_OPTION "-std:c++23preview")
  set(
    _modern_sqlite_msvc_stl_definitions
    _ITERATOR_DEBUG_LEVEL=0
    _MSVC_STL_HARDENING=1
  )
  # Intrusive STL proxies allocate inside noexcept operations during OOM.
  add_compile_definitions(
    "$<$<COMPILE_LANGUAGE:CXX>:${_modern_sqlite_msvc_stl_definitions}>"
  )
endif()

option(
  MODERN_SQLITE_BUILD_TESTS
  "Build Modern SQLite tests"
  ${PROJECT_IS_TOP_LEVEL}
)
option(
  MODERN_SQLITE_BUILD_SHARED_C_API
  "Build shared SQLite3 C API library"
  ON
)
option(
  MODERN_SQLITE_DROPIN_SQLITE3_NAME
  "Name the shared C API library sqlite3/libsqlite3 instead of modern_sqlite3 (use in isolated prefixes)"
  OFF
)
option(
  MODERN_SQLITE_INSTALL
  "Generate CMake install and pkg-config targets"
  ${PROJECT_IS_TOP_LEVEL}
)
option(
  MODERN_SQLITE_WARNINGS_AS_ERRORS
  "Treat Modern SQLite compiler warnings as errors"
  ON
)
option(MODERN_SQLITE_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(MODERN_SQLITE_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(MODERN_SQLITE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(
  MODERN_SQLITE_ENABLE_COVERAGE
  "Enable Clang source-based code coverage instrumentation (llvm-cov)"
  OFF
)
option(MODERN_SQLITE_ENABLE_CLANG_TIDY "Run clang-tidy during compilation" OFF)
option(MODERN_SQLITE_BUILD_FUZZERS "Build Clang libFuzzer targets" OFF)
option(MODERN_SQLITE_BUILD_BENCHMARKS "Build pinned read benchmark targets" OFF)
option(
  MODERN_SQLITE_ENABLE_INSTRUMENTATION
  "Compile and link optional instrumentation hooks"
  OFF
)
option(
  MODERN_SQLITE_ENABLE_LTO
  "Enable Link-Time Optimization (ThinLTO / GCC LTO / MSVC Whole Program Optimization)"
  OFF
)
set(
  MODERN_SQLITE_PGO_MODE
  "OFF"
  CACHE STRING
  "Profile-Guided Optimization mode: OFF, GENERATE, or USE"
)
set_property(CACHE MODERN_SQLITE_PGO_MODE PROPERTY STRINGS OFF GENERATE USE)
if(MSVC)
  set(_modern_sqlite_default_pgo_dir "${CMAKE_BINARY_DIR}")
else()
  set(_modern_sqlite_default_pgo_dir "${CMAKE_BINARY_DIR}/pgo-profiles")
endif()
set(
  MODERN_SQLITE_PGO_PROFILE_DIR
  "${_modern_sqlite_default_pgo_dir}"
  CACHE PATH
  "Directory for PGO profile data (GCC/MSVC) or path to merged .profdata file/directory (Clang)"
)
set(
  MODERN_SQLITE_PINNED_SQLITE_LIBRARY
  ""
  CACHE FILEPATH
  "Pinned SQLite shared library used only for oracle regeneration tests"
)
set(
  MODERN_SQLITE_PINNED_SQLITE_C
  ""
  CACHE FILEPATH
  "Pinned SQLite amalgamation source used by oracle and benchmark targets"
)
set(
  MODERN_SQLITE_PINNED_SQLITE_H
  ""
  CACHE FILEPATH
  "Pinned SQLite generated header used by oracle and benchmark targets"
)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/CompilerWarnings.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/ClangTidy.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/Coverage.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/Format.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/Optimization.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/Sanitizers.cmake")

modern_sqlite_configure_optimization()

add_library(modern_sqlite_project_options INTERFACE)
target_compile_features(modern_sqlite_project_options INTERFACE cxx_std_23)
if(MSVC)
  target_compile_definitions(
    modern_sqlite_project_options INTERFACE
    "$<$<COMPILE_LANGUAGE:CXX>:${_modern_sqlite_msvc_stl_definitions}>"
  )
  target_compile_options(
    modern_sqlite_project_options INTERFACE
    "$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus;/utf-8;/bigobj>"
  )
endif()
if(WIN32)
  set(MODERN_SQLITE_PLATFORM_SOURCE src/platform/windows_vfs.cpp)
  target_compile_definitions(
    modern_sqlite_project_options INTERFACE WIN32_LEAN_AND_MEAN NOMINMAX
  )
  target_link_libraries(modern_sqlite_project_options INTERFACE bcrypt)
elseif(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(MODERN_SQLITE_PLATFORM_SOURCE src/platform/posix_vfs.cpp)
else()
  message(FATAL_ERROR "Modern SQLite supports Windows, Linux and macOS")
endif()

add_library(modern_sqlite_project_warnings INTERFACE)
modern_sqlite_set_project_warnings(modern_sqlite_project_warnings INTERFACE)

add_library(
  modern_sqlite_instrumentation
  STATIC
  EXCLUDE_FROM_ALL
    src/instrumentation/counters.cpp
)
add_library(modern_sqlite::instrumentation ALIAS modern_sqlite_instrumentation)
target_include_directories(
  modern_sqlite_instrumentation
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>"
)
target_compile_definitions(
  modern_sqlite_instrumentation
  PUBLIC
    MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
)
target_link_libraries(
  modern_sqlite_instrumentation
  PUBLIC
    modern_sqlite_project_options
  PRIVATE
    "$<BUILD_INTERFACE:modern_sqlite_project_warnings>"
)
set_target_properties(
  modern_sqlite_instrumentation
  PROPERTIES
    EXPORT_NAME instrumentation
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
modern_sqlite_enable_sanitizers(modern_sqlite_instrumentation)
modern_sqlite_enable_clang_tidy(modern_sqlite_instrumentation)

set(
  MODERN_SQLITE_BASE_SOURCES
    src/base/bytes.cpp
    src/base/coding.cpp
    src/base/result.cpp
    src/text/text.cpp
)
set(
  MODERN_SQLITE_PLATFORM_SOURCES
    ${MODERN_SQLITE_PLATFORM_SOURCE}
    src/platform/memory_vfs.cpp
    src/platform/vfs.cpp
)
set(
  MODERN_SQLITE_RUNTIME_SOURCES
    src/runtime/aggregate_functions.cpp
    src/runtime/collation.cpp
    src/runtime/core_scalar_functions.cpp
    src/runtime/datetime_functions.cpp
    src/runtime/fts5_format.cpp
    src/runtime/fts5_functions.cpp
    src/runtime/fts5_lsm.cpp
    src/runtime/fts5_query.cpp
    src/runtime/fts5_tokenizer.cpp
    src/runtime/fts5_vtab.cpp
    src/runtime/function_registry.cpp
    src/runtime/json1_core.cpp
    src/runtime/json1_functions.cpp
    src/runtime/json1_vtab.cpp
    src/runtime/jsonb_codec.cpp
    src/runtime/math_string_functions.cpp
    src/runtime/printf_core.cpp
    src/runtime/printf_functions.cpp
    src/runtime/sql_value.cpp
    src/runtime/sqlite_float.cpp
    src/runtime/virtual_table.cpp
)
set(
  MODERN_SQLITE_SYNTAX_SOURCES
    src/syntax/ast.cpp
    src/syntax/ast_statements.cpp
    src/syntax/lexer.cpp
    src/syntax/parser.cpp
    src/syntax/parser_ddl.cpp
    src/syntax/parser_select.cpp
    src/syntax/parser_statements.cpp
)
set(
  MODERN_SQLITE_PAGER_SOURCES
    src/pager/pager.cpp
    src/pager/wal_pager.cpp
    src/pager/write_pager.cpp
    src/storage/cache/page_cache.cpp
    src/storage/database_format.cpp
    src/storage/journal/journal.cpp
    src/storage/journal/rollback_journal.cpp
    src/storage/journal/wal.cpp
    src/storage/journal/wal_group_commit.cpp
    src/storage/journal/wal_format.cpp
    src/storage/page_bitvec.cpp
)
set(
  MODERN_SQLITE_BYTECODE_SOURCES
    src/bytecode/program.cpp
    src/bytecode/program_analysis.cpp
    src/bytecode/program_dataflow.cpp
    src/bytecode/program_descriptors.cpp
    src/bytecode/program_fast_verify.cpp
    src/bytecode/program_validation.cpp
)
set(
  MODERN_SQLITE_STORAGE_SOURCES
    src/format/record_codec.cpp
    src/storage/btree/cursor.cpp
    src/storage/btree/cursor_seek.cpp
    src/storage/btree/database.cpp
    src/storage/btree/page.cpp
    src/storage/btree/page_index_search.cpp
    src/storage/btree/writer.cpp
    src/storage/btree/writer_balance.cpp
    src/storage/btree/writer_cell_array.cpp
    src/storage/btree/writer_ptrmap.cpp
    src/storage/btree/writer_bulk_index.cpp
    src/storage/btree/writer_cursor.cpp
    src/storage/btree/writer_cursor_fast.cpp
    src/storage/btree/writer_index_fast.cpp
    src/storage/btree/writer_index_ops.cpp
    src/storage/btree/writer_internal.cpp
    src/storage/btree/writer_mutable_page.cpp
    src/storage/btree/writer_table_ops.cpp
    src/temporary_storage/bounded_top_n.cpp
    src/temporary_storage/ephemeral_relation.cpp
    src/temporary_storage/ephemeral_relation_queue.cpp
    src/temporary_storage/ephemeral_relation_scan.cpp
    src/temporary_storage/record_sorter.cpp
    src/temporary_storage/record_sorter_pma.cpp
    src/temporary_storage/temporary_storage.cpp
    src/transaction/transaction_coordinator.cpp
    src/transaction/transaction_statement.cpp
)
set(
  MODERN_SQLITE_DIAGNOSTICS_SOURCES
    src/diagnostics/storage_inspector.cpp
)
set(
  MODERN_SQLITE_PLANNER_SOURCES
    src/binder/bind_construction.cpp
    src/binder/bind_cte.cpp
    src/binder/decorrelate_subqueries.cpp
    src/binder/rewrite_subqueries.cpp
    src/binder/bind_create_ddl.cpp
    src/binder/bind_ddl_dml.cpp
    src/binder/bind_dml_mutations.cpp
    src/binder/bind_drop_ctas_vtab.cpp
    src/binder/bind_expression_nodes.cpp
    src/binder/bind_expressions.cpp
    src/binder/bind_names.cpp
    src/binder/bind_ordering_aggregates.cpp
    src/binder/bind_pragma_alter.cpp
    src/binder/bind_query.cpp
    src/binder/bind_schema_constraints.cpp
    src/binder/bind_schema_expressions.cpp
    src/binder/bind_sources.cpp
    src/binder/bind_views_triggers.cpp
    src/binder/bind_window.cpp
    src/binder/bound_select.cpp
    src/binder/expression_comparison.cpp
    src/catalog/catalog.cpp
    src/catalog/catalog_loader.cpp
    src/catalog/catalog_loader_tables.cpp
    src/optimizer/aggregate_compound_validation.cpp
    src/optimizer/index_analysis.cpp
    src/optimizer/partial_index_implication.cpp
    src/optimizer/physical_plan.cpp
    src/optimizer/physical_plan_explain.cpp
    src/optimizer/predicate_analysis.cpp
    src/optimizer/where_loop_candidates.cpp
    src/optimizer/where_loop_solver.cpp
    src/planner/logical_plan.cpp
)
set(
  MODERN_SQLITE_LOWERING_SOURCES
    src/lowering/aggregate_modifier_lowering.cpp
    src/lowering/global_aggregate_access.cpp
    src/lowering/grouped_aggregate_lowering.cpp
    src/lowering/lower_access.cpp
    src/lowering/lower_aggregates_ordering.cpp
    src/lowering/lower_builder_values.cpp
    src/lowering/lower_compound_distinct.cpp
    src/lowering/lower_constraints.cpp
    src/lowering/lower_descriptors.cpp
    src/lowering/lower_expressions.cpp
    src/lowering/lower_inspect.cpp
    src/lowering/lower_join_loops.cpp
    src/lowering/lower_ddl.cpp
    src/lowering/lower_mutation_descriptors.cpp
    src/lowering/lower_mutations.cpp
    src/lowering/lower_nested_queries.cpp
    src/lowering/lower_registers.cpp
    src/lowering/lower_streaming_joins.cpp
    src/lowering/lower_window.cpp
    src/lowering/plan_lowering.cpp
)
set(
  MODERN_SQLITE_VM_SOURCES
    src/vm/vm.cpp
    src/vm/vm_capabilities.cpp
    src/vm/vm_cursor_mutation.cpp
    src/vm/vm_fast_ops_analysis.cpp
    src/vm/vm_fast_ops_build.cpp
    src/vm/vm_fast_ops_capabilities.cpp
    src/vm/vm_fast_ops_exec.cpp
    src/vm/vm_fast_ops_helpers.cpp
    src/vm/vm_fast_ops_postpass.cpp
    src/vm/vm_hash_group.cpp
    src/vm/vm_hash_join.cpp
    src/vm/vm_lifecycle.cpp
    src/vm/vm_step.cpp
    src/vm/vm_window.cpp
    src/vm/vm_window_eval.cpp
)
set(
  MODERN_SQLITE_SESSION_SOURCES
    src/session/read_session.cpp
    src/session/session_registrations.cpp
    src/session/session_sql_runner.cpp
    src/session/write_session.cpp
    src/session/write_statement.cpp
    src/session/write_session_alter.cpp
    src/session/write_session_alter_rewrite.cpp
    src/session/write_session_attached.cpp
    src/session/write_session_drop_ctas.cpp
    src/session/write_session_blob_serialize.cpp
    src/session/write_session_command_steps.cpp
    src/session/write_session_ddl_helpers.cpp
    src/session/write_session_ddl_steps.cpp
    src/session/write_session_ext.cpp
    src/session/write_session_fk.cpp
    src/session/write_session_explain.cpp
    src/session/write_session_integrity.cpp
    src/session/write_session_metadata.cpp
    src/session/write_session_pragma.cpp
    src/session/write_session_pragma_av.cpp
    src/session/write_session_pragma_vtab.cpp
    src/session/write_session_optimize.cpp
    src/session/write_session_trigger_storage.cpp
    src/session/write_session_triggers.cpp
    src/session/write_session_triggers_prepare.cpp
    src/session/write_session_triggers_steps.cpp
    src/session/write_session_update_from.cpp
    src/session/write_session_upsert_returning.cpp
    src/session/write_session_vacuum.cpp
    src/session/write_session_vtab.cpp
    src/session/write_session_without_rowid.cpp
)

set(
  MODERN_SQLITE_ENGINE_SOURCES
    ${MODERN_SQLITE_BASE_SOURCES}
    ${MODERN_SQLITE_PLATFORM_SOURCES}
    ${MODERN_SQLITE_RUNTIME_SOURCES}
    ${MODERN_SQLITE_SYNTAX_SOURCES}
    ${MODERN_SQLITE_PAGER_SOURCES}
    ${MODERN_SQLITE_BYTECODE_SOURCES}
    ${MODERN_SQLITE_STORAGE_SOURCES}
    ${MODERN_SQLITE_DIAGNOSTICS_SOURCES}
    ${MODERN_SQLITE_PLANNER_SOURCES}
    ${MODERN_SQLITE_LOWERING_SOURCES}
    ${MODERN_SQLITE_VM_SOURCES}
    ${MODERN_SQLITE_SESSION_SOURCES}
)

function(modern_sqlite_add_layer_library target_name)
  cmake_parse_arguments(ARG "" "ALIAS" "SOURCES;PUBLIC_DEPS" ${ARGN})
  add_library(
    "${target_name}"
    STATIC
      ${ARG_SOURCES}
  )
  add_library("${ARG_ALIAS}" ALIAS "${target_name}")
  target_include_directories(
    "${target_name}"
    PUBLIC
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
      "$<INSTALL_INTERFACE:include>"
  )
  target_link_libraries(
    "${target_name}"
    PUBLIC
      modern_sqlite_project_options
      ${ARG_PUBLIC_DEPS}
    PRIVATE
      "$<BUILD_INTERFACE:modern_sqlite_project_warnings>"
  )
  string(REGEX REPLACE "^modern_sqlite::" "" _modern_sqlite_export_name "${ARG_ALIAS}")
  set_target_properties(
    "${target_name}"
    PROPERTIES
      EXPORT_NAME "${_modern_sqlite_export_name}"
      POSITION_INDEPENDENT_CODE ON
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON
  )
  modern_sqlite_enable_sanitizers("${target_name}")
  modern_sqlite_enable_coverage("${target_name}")
  modern_sqlite_enable_optimization("${target_name}")
  modern_sqlite_enable_clang_tidy("${target_name}")
endfunction()

# Acyclic layered engine library DAG matching docs/architecture.md:
modern_sqlite_add_layer_library(
  modern_sqlite_base
  ALIAS modern_sqlite::base
  SOURCES ${MODERN_SQLITE_BASE_SOURCES}
)
modern_sqlite_add_layer_library(
  modern_sqlite_platform
  ALIAS modern_sqlite::platform
  SOURCES ${MODERN_SQLITE_PLATFORM_SOURCES}
  PUBLIC_DEPS modern_sqlite::base
)
modern_sqlite_add_layer_library(
  modern_sqlite_runtime
  ALIAS modern_sqlite::runtime
  SOURCES ${MODERN_SQLITE_RUNTIME_SOURCES}
  PUBLIC_DEPS modern_sqlite::base
)
modern_sqlite_add_layer_library(
  modern_sqlite_syntax
  ALIAS modern_sqlite::syntax
  SOURCES ${MODERN_SQLITE_SYNTAX_SOURCES}
  PUBLIC_DEPS modern_sqlite::base
)
modern_sqlite_set_stack_frame_limit(modern_sqlite_syntax 4096 8192)
modern_sqlite_add_layer_library(
  modern_sqlite_pager
  ALIAS modern_sqlite::pager
  SOURCES ${MODERN_SQLITE_PAGER_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::platform
)
modern_sqlite_add_layer_library(
  modern_sqlite_bytecode
  ALIAS modern_sqlite::bytecode
  SOURCES ${MODERN_SQLITE_BYTECODE_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::runtime
)
modern_sqlite_add_layer_library(
  modern_sqlite_storage
  ALIAS modern_sqlite::storage
  SOURCES ${MODERN_SQLITE_STORAGE_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::platform
    modern_sqlite::runtime
    modern_sqlite::pager
)
modern_sqlite_add_layer_library(
  modern_sqlite_diagnostics
  ALIAS modern_sqlite::diagnostics
  SOURCES ${MODERN_SQLITE_DIAGNOSTICS_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::platform
    modern_sqlite::runtime
    modern_sqlite::pager
    modern_sqlite::storage
)
modern_sqlite_add_layer_library(
  modern_sqlite_planner
  ALIAS modern_sqlite::planner
  SOURCES ${MODERN_SQLITE_PLANNER_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::runtime
    modern_sqlite::syntax
    modern_sqlite::pager
    modern_sqlite::storage
)
modern_sqlite_set_stack_frame_limit(modern_sqlite_planner 8192 32768)
modern_sqlite_add_layer_library(
  modern_sqlite_lowering
  ALIAS modern_sqlite::lowering
  SOURCES ${MODERN_SQLITE_LOWERING_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::runtime
    modern_sqlite::bytecode
    modern_sqlite::planner
)
modern_sqlite_set_stack_frame_limit(modern_sqlite_lowering 10240 24576)
modern_sqlite_add_layer_library(
  modern_sqlite_vm
  ALIAS modern_sqlite::vm
  SOURCES ${MODERN_SQLITE_VM_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::runtime
    modern_sqlite::bytecode
    modern_sqlite::pager
    modern_sqlite::storage
)

set(
  MODERN_SQLITE_LOWER_LAYER_TARGETS
    modern_sqlite_base
    modern_sqlite_platform
    modern_sqlite_runtime
    modern_sqlite_syntax
    modern_sqlite_pager
    modern_sqlite_bytecode
    modern_sqlite_storage
    modern_sqlite_diagnostics
    modern_sqlite_planner
    modern_sqlite_lowering
    modern_sqlite_vm
)

modern_sqlite_add_layer_library(
  modern_sqlite
  ALIAS modern_sqlite::modern_sqlite
  SOURCES ${MODERN_SQLITE_SESSION_SOURCES}
  PUBLIC_DEPS
    modern_sqlite::base
    modern_sqlite::platform
    modern_sqlite::runtime
    modern_sqlite::syntax
    modern_sqlite::pager
    modern_sqlite::bytecode
    modern_sqlite::storage
    modern_sqlite::diagnostics
    modern_sqlite::planner
    modern_sqlite::lowering
    modern_sqlite::vm
)
# Ensure `--target modern_sqlite` builds every lower layer (e.g. full-quality clang-tidy checks).
add_dependencies(modern_sqlite ${MODERN_SQLITE_LOWER_LAYER_TARGETS})

if(MODERN_SQLITE_BUILD_FUZZERS)
  include(CheckCXXSourceCompiles)
  set(_modern_sqlite_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")

  set(CMAKE_REQUIRED_FLAGS
      "${_modern_sqlite_saved_required_flags} -fsanitize=fuzzer-no-link")
  check_cxx_source_compiles(
    "int main() { return 0; }"
    MODERN_SQLITE_HAS_FUZZER_NO_LINK
  )

  set(CMAKE_REQUIRED_FLAGS
      "${_modern_sqlite_saved_required_flags} -fsanitize=fuzzer")
  check_cxx_source_compiles(
    "
      #include <cstddef>
      extern \"C\" int LLVMFuzzerTestOneInput(
          const unsigned char*, std::size_t) {
        return 0;
      }
    "
    MODERN_SQLITE_HAS_FUZZER_RUNTIME
  )
  set(CMAKE_REQUIRED_FLAGS "${_modern_sqlite_saved_required_flags}")
  unset(_modern_sqlite_saved_required_flags)

  if(NOT MODERN_SQLITE_HAS_FUZZER_NO_LINK OR
     NOT MODERN_SQLITE_HAS_FUZZER_RUNTIME)
    message(
      FATAL_ERROR
      "MODERN_SQLITE_BUILD_FUZZERS requires working "
      "-fsanitize=fuzzer-no-link and -fsanitize=fuzzer flags"
    )
  endif()

  add_library(
    modern_sqlite_fuzz_engine
    STATIC
      ${MODERN_SQLITE_ENGINE_SOURCES}
  )
  target_include_directories(
    modern_sqlite_fuzz_engine
    PUBLIC
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
      "$<INSTALL_INTERFACE:include>"
  )
  target_link_libraries(
    modern_sqlite_fuzz_engine
    PUBLIC
      modern_sqlite_project_options
    PRIVATE
      modern_sqlite_project_warnings
  )
  target_compile_options(
    modern_sqlite_fuzz_engine
    PRIVATE
      -fsanitize=fuzzer-no-link
  )
  modern_sqlite_enable_sanitizers(modern_sqlite_fuzz_engine)
  modern_sqlite_enable_clang_tidy(modern_sqlite_fuzz_engine)

  add_executable(
    modern_sqlite_read_sql_fuzz
    tests/fuzz/read_sql_fuzz.cpp
    tests/fuzz/read_sql_fuzzer_main.cpp
  )
  target_compile_definitions(
    modern_sqlite_read_sql_fuzz
    PRIVATE
      MODERN_SQLITE_READ_FUZZ_DATABASE="${PROJECT_SOURCE_DIR}/tests/fixtures/read_compatibility/sqlite-3.54.0-read-compatibility.db"
      MODERN_SQLITE_JOINED_INDEX_FUZZ_DATABASE="${PROJECT_SOURCE_DIR}/tests/fixtures/joined_index/sqlite-3.54.0-joined-index.db"
  )

  add_executable(
    modern_sqlite_read_database_fuzz
    tests/fuzz/database_image_fuzz.cpp
    tests/fuzz/database_image_fuzzer_main.cpp
  )

  add_executable(
    modern_sqlite_write_sql_fuzz
    tests/fuzz/write_sql_fuzz.cpp
    tests/fuzz/write_sql_fuzzer_main.cpp
  )

  add_executable(
    modern_sqlite_write_database_fuzz
    tests/fuzz/write_database_image_fuzz.cpp
    tests/fuzz/write_database_image_fuzzer_main.cpp
  )

  add_executable(
    modern_sqlite_wal_frame_fuzz
    tests/fuzz/wal_frame_fuzz.cpp
    tests/fuzz/wal_frame_fuzzer_main.cpp
  )

  add_executable(
    modern_sqlite_jsonb_fuzz
    tests/fuzz/jsonb_fuzz.cpp
    tests/fuzz/jsonb_fuzzer_main.cpp
  )

  add_library(
    modern_sqlite_fuzz_c_api
    STATIC
      src/api/sqlite3_c_api.cpp
      src/api/sqlite3_c_api_ext.cpp
      src/api/sqlite3_c_api_loadext.cpp
      src/api/sqlite3_c_api_metadata.cpp
      src/api/sqlite3_c_api_stmt.cpp
      src/api/sqlite3_c_api_util.cpp
      src/api/sqlite3_c_api_vfs.cpp
      src/api/sqlite3_c_api_vtab.cpp
  )
  target_include_directories(
    modern_sqlite_fuzz_c_api
    PUBLIC
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/modern_sqlite/api>"
  )
  target_link_libraries(
    modern_sqlite_fuzz_c_api
    PUBLIC
      modern_sqlite_project_options
    PRIVATE
      modern_sqlite_fuzz_engine
      ${CMAKE_DL_LIBS}
      modern_sqlite_project_warnings
  )
  target_compile_options(modern_sqlite_fuzz_c_api PRIVATE -fsanitize=fuzzer-no-link)
  modern_sqlite_enable_sanitizers(modern_sqlite_fuzz_c_api)
  modern_sqlite_enable_clang_tidy(modern_sqlite_fuzz_c_api)

  add_executable(
    modern_sqlite_fts5_deserialize_fuzz
    tests/fuzz/fts5_deserialize_fuzz.cpp
    tests/fuzz/fts5_deserialize_fuzzer_main.cpp
  )
  target_link_libraries(
    modern_sqlite_fts5_deserialize_fuzz
    PRIVATE
      modern_sqlite_fuzz_c_api
  )

  foreach(
    fuzz_target
    IN ITEMS
      modern_sqlite_read_sql_fuzz
      modern_sqlite_read_database_fuzz
      modern_sqlite_write_sql_fuzz
      modern_sqlite_write_database_fuzz
      modern_sqlite_wal_frame_fuzz
      modern_sqlite_jsonb_fuzz
      modern_sqlite_fts5_deserialize_fuzz
  )
    target_link_libraries(
      "${fuzz_target}"
      PRIVATE
        modern_sqlite_fuzz_engine
    )
    target_compile_options("${fuzz_target}" PRIVATE -fsanitize=fuzzer-no-link)
    target_link_options("${fuzz_target}" PRIVATE -fsanitize=fuzzer)
    modern_sqlite_set_project_warnings("${fuzz_target}" PRIVATE)
    modern_sqlite_enable_clang_tidy("${fuzz_target}")
  endforeach()
endif()

if(MODERN_SQLITE_BUILD_BENCHMARKS)
  if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
    message(FATAL_ERROR "Pinned performance benchmarks require a Release build")
  endif()
  if(MODERN_SQLITE_ENABLE_ASAN OR
     MODERN_SQLITE_ENABLE_UBSAN OR
     MODERN_SQLITE_ENABLE_TSAN OR
     MODERN_SQLITE_ENABLE_COVERAGE OR
     MODERN_SQLITE_ENABLE_INSTRUMENTATION)
    message(
      FATAL_ERROR
      "Pinned timing benchmarks require sanitizers, coverage and ordinary instrumentation to be disabled"
    )
  endif()
endif()

if(MODERN_SQLITE_BUILD_BENCHMARKS OR
   (MODERN_SQLITE_BUILD_TESTS AND
    NOT MODERN_SQLITE_PINNED_SQLITE_C STREQUAL "" AND
    NOT MODERN_SQLITE_PINNED_SQLITE_H STREQUAL ""))
  include("${PROJECT_SOURCE_DIR}/cmake/PinnedSqlite.cmake")
  if(MODERN_SQLITE_BUILD_TESTS AND MODERN_SQLITE_PINNED_SQLITE_LIBRARY STREQUAL "")
    set(
      MODERN_SQLITE_PINNED_SQLITE_LIBRARY
      "$<TARGET_FILE:modern_sqlite_benchmark_sqlite_shared>"
    )
  endif()
endif()

if(MODERN_SQLITE_BUILD_BENCHMARKS)
  execute_process(
    COMMAND git rev-parse HEAD
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    RESULT_VARIABLE _modern_sqlite_benchmark_git_revision_result
    OUTPUT_VARIABLE MODERN_SQLITE_BENCHMARK_GIT_REVISION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
  execute_process(
    COMMAND git rev-parse HEAD^{tree}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    RESULT_VARIABLE _modern_sqlite_benchmark_git_tree_result
    OUTPUT_VARIABLE MODERN_SQLITE_BENCHMARK_GIT_TREE
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
  if(NOT _modern_sqlite_benchmark_git_revision_result EQUAL 0 OR
     NOT _modern_sqlite_benchmark_git_tree_result EQUAL 0)
    message(FATAL_ERROR "Pinned performance benchmarks require Git source identity")
  endif()
  set(_modern_sqlite_benchmark_generated_dir
      "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${_modern_sqlite_benchmark_generated_dir}")
  configure_file(
    benchmarks/read_performance_build_config.hpp.in
    "${_modern_sqlite_benchmark_generated_dir}/read_performance_build_config.hpp"
    @ONLY
  )
  configure_file(
    benchmarks/index_performance_build_config.hpp.in
    "${_modern_sqlite_benchmark_generated_dir}/index_performance_build_config.hpp"
    @ONLY
  )
  configure_file(
    benchmarks/order_by_performance_build_config.hpp.in
    "${_modern_sqlite_benchmark_generated_dir}/order_by_performance_build_config.hpp"
    @ONLY
  )
  configure_file(
    benchmarks/write_performance_build_config.hpp.in
    "${_modern_sqlite_benchmark_generated_dir}/write_performance_build_config.hpp"
    @ONLY
  )

  add_executable(
    modern_sqlite_read_benchmark
    benchmarks/read_performance.cpp
  )
  target_include_directories(
    modern_sqlite_read_benchmark
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_link_libraries(
    modern_sqlite_read_benchmark
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(modern_sqlite_read_benchmark PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_read_benchmark)

  add_executable(
    modern_sqlite_index_benchmark
    benchmarks/index_performance.cpp
  )
  target_include_directories(
    modern_sqlite_index_benchmark
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_link_libraries(
    modern_sqlite_index_benchmark
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(modern_sqlite_index_benchmark PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_index_benchmark)

  add_executable(
    modern_sqlite_order_by_benchmark
    benchmarks/order_by_performance.cpp
  )
  target_include_directories(
    modern_sqlite_order_by_benchmark
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_link_libraries(
    modern_sqlite_order_by_benchmark
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(modern_sqlite_order_by_benchmark PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_order_by_benchmark)

  add_executable(
    modern_sqlite_distinct_compound_benchmark
    benchmarks/distinct_compound_performance.cpp
  )
  target_include_directories(
    modern_sqlite_distinct_compound_benchmark
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_link_libraries(
    modern_sqlite_distinct_compound_benchmark
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(modern_sqlite_distinct_compound_benchmark PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_distinct_compound_benchmark)

  add_executable(
    modern_sqlite_aggregate_benchmark
    benchmarks/aggregate_performance.cpp
  )
  target_include_directories(
    modern_sqlite_aggregate_benchmark
    PRIVATE "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_link_libraries(
    modern_sqlite_aggregate_benchmark
    PRIVATE modern_sqlite::modern_sqlite modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(modern_sqlite_aggregate_benchmark PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_aggregate_benchmark)

  add_executable(
    modern_sqlite_write_benchmark
    benchmarks/write_performance.cpp
  )
  target_include_directories(
    modern_sqlite_write_benchmark
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_link_libraries(
    modern_sqlite_write_benchmark
    PRIVATE
      modern_sqlite::modern_sqlite
      modern_sqlite_benchmark_sqlite
  )
  modern_sqlite_set_project_warnings(modern_sqlite_write_benchmark PRIVATE)
  modern_sqlite_enable_clang_tidy(modern_sqlite_write_benchmark)

  add_library(
    modern_sqlite_diagnostic_engine
    STATIC
      ${MODERN_SQLITE_ENGINE_SOURCES}
  )
  target_include_directories(
    modern_sqlite_diagnostic_engine
    PUBLIC
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
      "$<INSTALL_INTERFACE:include>"
  )
  target_compile_definitions(
    modern_sqlite_diagnostic_engine
    PUBLIC
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
    PRIVATE
      MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE=1
  )
  target_link_libraries(
    modern_sqlite_diagnostic_engine
    PUBLIC
      modern_sqlite_project_options
    PRIVATE
      modern_sqlite_project_warnings
      modern_sqlite::instrumentation
  )
  modern_sqlite_enable_sanitizers(modern_sqlite_diagnostic_engine)
  modern_sqlite_enable_clang_tidy(modern_sqlite_diagnostic_engine)

  add_executable(
    modern_sqlite_read_diagnostics
    benchmarks/read_performance.cpp
  )
  target_include_directories(
    modern_sqlite_read_diagnostics
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_compile_definitions(
    modern_sqlite_read_diagnostics
    PRIVATE
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
      MODERN_SQLITE_READ_PERFORMANCE_DIAGNOSTICS=1
  )
  target_link_libraries(
    modern_sqlite_read_diagnostics
    PRIVATE
      modern_sqlite_diagnostic_engine
      modern_sqlite_benchmark_sqlite
      modern_sqlite::instrumentation
  )
  modern_sqlite_set_project_warnings(modern_sqlite_read_diagnostics PRIVATE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(
      modern_sqlite_read_diagnostics
      PRIVATE
        -Wno-mismatched-new-delete
    )
  endif()
  modern_sqlite_enable_clang_tidy(modern_sqlite_read_diagnostics)

  add_executable(
    modern_sqlite_index_diagnostics
    benchmarks/index_performance.cpp
  )
  target_include_directories(
    modern_sqlite_index_diagnostics
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_compile_definitions(
    modern_sqlite_index_diagnostics
    PRIVATE
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
      MODERN_SQLITE_INDEX_PERFORMANCE_DIAGNOSTICS=1
  )
  target_link_libraries(
    modern_sqlite_index_diagnostics
    PRIVATE
      modern_sqlite_diagnostic_engine
      modern_sqlite_benchmark_sqlite
      modern_sqlite::instrumentation
  )
  modern_sqlite_set_project_warnings(modern_sqlite_index_diagnostics PRIVATE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(
      modern_sqlite_index_diagnostics
      PRIVATE
        -Wno-mismatched-new-delete
    )
  endif()
  modern_sqlite_enable_clang_tidy(modern_sqlite_index_diagnostics)

  add_executable(
    modern_sqlite_order_by_diagnostics
    benchmarks/order_by_performance.cpp
  )
  target_include_directories(
    modern_sqlite_order_by_diagnostics
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_compile_definitions(
    modern_sqlite_order_by_diagnostics
    PRIVATE
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
      MODERN_SQLITE_ORDER_BY_PERFORMANCE_DIAGNOSTICS=1
  )
  target_link_libraries(
    modern_sqlite_order_by_diagnostics
    PRIVATE
      modern_sqlite_diagnostic_engine
      modern_sqlite_benchmark_sqlite
      modern_sqlite::instrumentation
  )
  modern_sqlite_set_project_warnings(modern_sqlite_order_by_diagnostics PRIVATE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(
      modern_sqlite_order_by_diagnostics
      PRIVATE
        -Wno-mismatched-new-delete
    )
  endif()
  modern_sqlite_enable_clang_tidy(modern_sqlite_order_by_diagnostics)

  add_executable(
    modern_sqlite_distinct_compound_diagnostics
    benchmarks/distinct_compound_performance.cpp
  )
  target_include_directories(
    modern_sqlite_distinct_compound_diagnostics
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_compile_definitions(
    modern_sqlite_distinct_compound_diagnostics
    PRIVATE
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
      MODERN_SQLITE_ORDER_BY_PERFORMANCE_DIAGNOSTICS=1
  )
  target_link_libraries(
    modern_sqlite_distinct_compound_diagnostics
    PRIVATE
      modern_sqlite_diagnostic_engine
      modern_sqlite_benchmark_sqlite
      modern_sqlite::instrumentation
  )
  modern_sqlite_set_project_warnings(modern_sqlite_distinct_compound_diagnostics PRIVATE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(
      modern_sqlite_distinct_compound_diagnostics
      PRIVATE
        -Wno-mismatched-new-delete
    )
  endif()
  modern_sqlite_enable_clang_tidy(modern_sqlite_distinct_compound_diagnostics)

  add_executable(
    modern_sqlite_aggregate_diagnostics
    benchmarks/aggregate_performance.cpp
  )
  target_include_directories(
    modern_sqlite_aggregate_diagnostics
    PRIVATE "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_compile_definitions(
    modern_sqlite_aggregate_diagnostics
    PRIVATE
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
      MODERN_SQLITE_ORDER_BY_PERFORMANCE_DIAGNOSTICS=1
  )
  target_link_libraries(
    modern_sqlite_aggregate_diagnostics
    PRIVATE
      modern_sqlite_diagnostic_engine
      modern_sqlite_benchmark_sqlite
      modern_sqlite::instrumentation
  )
  modern_sqlite_set_project_warnings(modern_sqlite_aggregate_diagnostics PRIVATE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(
      modern_sqlite_aggregate_diagnostics PRIVATE -Wno-mismatched-new-delete
    )
  endif()
  modern_sqlite_enable_clang_tidy(modern_sqlite_aggregate_diagnostics)

  add_executable(
    modern_sqlite_write_diagnostics
    benchmarks/write_performance.cpp
  )
  target_include_directories(
    modern_sqlite_write_diagnostics
    PRIVATE
      "${_modern_sqlite_benchmark_generated_dir}"
  )
  target_compile_definitions(
    modern_sqlite_write_diagnostics
    PRIVATE
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
      MODERN_SQLITE_WRITE_PERFORMANCE_DIAGNOSTICS=1
  )
  target_link_libraries(
    modern_sqlite_write_diagnostics
    PRIVATE
      modern_sqlite_diagnostic_engine
      modern_sqlite_benchmark_sqlite
      modern_sqlite::instrumentation
  )
  modern_sqlite_set_project_warnings(modern_sqlite_write_diagnostics PRIVATE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(
      modern_sqlite_write_diagnostics
      PRIVATE
        -Wno-mismatched-new-delete
    )
  endif()
  modern_sqlite_enable_clang_tidy(modern_sqlite_write_diagnostics)

  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  set(_modern_sqlite_parser_generated_c
      "${_modern_sqlite_benchmark_generated_dir}/native_parser_sqlite.c")
  set_property(
    DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/tools/prepare_native_parser.py"
  )
  execute_process(
    COMMAND
      "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/prepare_native_parser.py"
      --reference "${MODERN_SQLITE_PINNED_SQLITE_C}"
      --output "${_modern_sqlite_parser_generated_c}"
    RESULT_VARIABLE _modern_sqlite_parser_generation_result
  )
  if(NOT _modern_sqlite_parser_generation_result EQUAL 0)
    message(FATAL_ERROR "Pinned SELECT syntax adapter generation failed")
  endif()
  file(SHA256 "${_modern_sqlite_parser_generated_c}" _modern_sqlite_parser_generated_sha256)
  configure_file(
    benchmarks/preparation_performance_build_config.hpp.in
    "${_modern_sqlite_benchmark_generated_dir}/preparation_performance_build_config.hpp"
    @ONLY
  )

  foreach(_modern_sqlite_preparation_mode IN ITEMS benchmark diagnostics)
    if(_modern_sqlite_preparation_mode STREQUAL "diagnostics")
      set(_modern_sqlite_preparation_diagnostics 1)
      set(_modern_sqlite_preparation_engine modern_sqlite_diagnostic_engine)
    else()
      set(_modern_sqlite_preparation_diagnostics 0)
      set(_modern_sqlite_preparation_engine modern_sqlite::modern_sqlite)
    endif()
    set(_modern_sqlite_parser_target
        "modern_sqlite_native_parser_${_modern_sqlite_preparation_mode}")
    add_library(
      ${_modern_sqlite_parser_target} STATIC EXCLUDE_FROM_ALL
      benchmarks/native_parser_adapter.c
    )
    set_target_properties(
      ${_modern_sqlite_parser_target}
      PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED YES C_EXTENSIONS YES
    )
    target_compile_definitions(
      ${_modern_sqlite_parser_target}
      PRIVATE
        NDEBUG SQLITE_DQS=3 SQLITE_THREADSAFE=0
        MODERN_SQLITE_READ_PERFORMANCE_DIAGNOSTICS=${_modern_sqlite_preparation_diagnostics}
    )
    target_include_directories(
      ${_modern_sqlite_parser_target} PRIVATE "${_modern_sqlite_benchmark_generated_dir}"
    )
    target_link_libraries(${_modern_sqlite_parser_target} PRIVATE ${CMAKE_DL_LIBS})
    if(UNIX AND NOT APPLE)
      target_link_libraries(${_modern_sqlite_parser_target} PRIVATE m)
    endif()
    set(_modern_sqlite_preparation_target
        "modern_sqlite_preparation_${_modern_sqlite_preparation_mode}")
    add_executable(${_modern_sqlite_preparation_target} benchmarks/preparation_performance.cpp)
    target_include_directories(
      ${_modern_sqlite_preparation_target} PRIVATE "${_modern_sqlite_benchmark_generated_dir}"
    )
    target_compile_definitions(
      ${_modern_sqlite_preparation_target}
      PRIVATE
        MODERN_SQLITE_READ_PERFORMANCE_DIAGNOSTICS=${_modern_sqlite_preparation_diagnostics}
    )
    target_link_libraries(
      ${_modern_sqlite_preparation_target}
      PRIVATE
        ${_modern_sqlite_preparation_engine}
        ${_modern_sqlite_parser_target}
        modern_sqlite_benchmark_sqlite
    )
    modern_sqlite_set_project_warnings(${_modern_sqlite_preparation_target} PRIVATE)
    modern_sqlite_enable_clang_tidy(${_modern_sqlite_preparation_target})
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND _modern_sqlite_preparation_diagnostics)
      target_compile_options(
        ${_modern_sqlite_preparation_target} PRIVATE -Wno-mismatched-new-delete
      )
    endif()
  endforeach()
endif()

add_executable(
  modern_sqlite_inspect
  tools/modern_sqlite_inspect.cpp
)
target_link_libraries(
  modern_sqlite_inspect
  PRIVATE
    modern_sqlite::diagnostics
)
modern_sqlite_set_project_warnings(modern_sqlite_inspect PRIVATE)
modern_sqlite_enable_optimization(modern_sqlite_inspect)
modern_sqlite_enable_clang_tidy(modern_sqlite_inspect)

add_executable(
  modern_sqlite_read_trace
  tools/modern_sqlite_read_trace.cpp
)
target_link_libraries(
  modern_sqlite_read_trace
  PRIVATE
    modern_sqlite::modern_sqlite
)
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(modern_sqlite_read_trace PRIVATE "LINKER:-no_exported_symbols")
endif()
modern_sqlite_set_project_warnings(modern_sqlite_read_trace PRIVATE)
modern_sqlite_enable_optimization(modern_sqlite_read_trace)
modern_sqlite_enable_clang_tidy(modern_sqlite_read_trace)

add_library(
  modern_sqlite_c_api
  STATIC
    src/api/sqlite3_c_api.cpp
    src/api/sqlite3_c_api_ext.cpp
    src/api/sqlite3_c_api_loadext.cpp
    src/api/sqlite3_c_api_metadata.cpp
    src/api/sqlite3_c_api_stmt.cpp
    src/api/sqlite3_c_api_util.cpp
    src/api/sqlite3_c_api_vfs.cpp
    src/api/sqlite3_c_api_vtab.cpp
)
add_library(modern_sqlite::c_api ALIAS modern_sqlite_c_api)
target_include_directories(
  modern_sqlite_c_api
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/modern_sqlite/api>"
    "$<INSTALL_INTERFACE:include>"
    "$<INSTALL_INTERFACE:include/modern_sqlite/api>"
)
target_link_libraries(
  modern_sqlite_c_api
  PUBLIC
    modern_sqlite_project_options
  PRIVATE
    modern_sqlite::modern_sqlite
    ${CMAKE_DL_LIBS}
    "$<BUILD_INTERFACE:modern_sqlite_project_warnings>"
)
set_target_properties(
  modern_sqlite_c_api
  PROPERTIES
    EXPORT_NAME c_api
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
modern_sqlite_enable_sanitizers(modern_sqlite_c_api)
modern_sqlite_enable_coverage(modern_sqlite_c_api)
modern_sqlite_enable_optimization(modern_sqlite_c_api)
modern_sqlite_enable_clang_tidy(modern_sqlite_c_api)

if(MODERN_SQLITE_BUILD_SHARED_C_API)
  add_library(
    modern_sqlite_c_api_shared
    SHARED
      src/api/sqlite3_c_api.cpp
      src/api/sqlite3_c_api_ext.cpp
      src/api/sqlite3_c_api_loadext.cpp
      src/api/sqlite3_c_api_metadata.cpp
      src/api/sqlite3_c_api_stmt.cpp
      src/api/sqlite3_c_api_util.cpp
      src/api/sqlite3_c_api_vfs.cpp
      src/api/sqlite3_c_api_vtab.cpp
  )
  add_library(modern_sqlite::c_api_shared ALIAS modern_sqlite_c_api_shared)
  target_include_directories(
    modern_sqlite_c_api_shared
    PUBLIC
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/modern_sqlite/api>"
      "$<INSTALL_INTERFACE:include>"
      "$<INSTALL_INTERFACE:include/modern_sqlite/api>"
  )
  target_compile_definitions(
    modern_sqlite_c_api_shared
    PRIVATE
      MODERN_SQLITE_C_API_SHARED_EXPORTS
    INTERFACE
      MODERN_SQLITE_C_API_SHARED_IMPORTS
  )
  target_link_libraries(
    modern_sqlite_c_api_shared
    PRIVATE
      modern_sqlite::modern_sqlite
      ${CMAKE_DL_LIBS}
      "$<BUILD_INTERFACE:modern_sqlite_project_warnings>"
  )
  if(MODERN_SQLITE_DROPIN_SQLITE3_NAME)
    set(_modern_sqlite_shared_c_api_name sqlite3)
  else()
    set(_modern_sqlite_shared_c_api_name modern_sqlite3)
  endif()
  set_target_properties(
    modern_sqlite_c_api_shared
    PROPERTIES
      EXPORT_NAME c_api_shared
      OUTPUT_NAME "${_modern_sqlite_shared_c_api_name}"
      VERSION 3.54.0
      SOVERSION 0
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON
  )
  if(APPLE)
    target_link_options(
      modern_sqlite_c_api_shared
      PRIVATE
        "LINKER:-exported_symbols_list,${PROJECT_SOURCE_DIR}/src/api/sqlite3_exports.exp"
    )
    set_property(
      TARGET modern_sqlite_c_api_shared
      APPEND PROPERTY LINK_DEPENDS "${PROJECT_SOURCE_DIR}/src/api/sqlite3_exports.exp"
    )
  elseif(UNIX)
    target_link_options(
      modern_sqlite_c_api_shared
      PRIVATE
        "LINKER:--exclude-libs,ALL"
        "LINKER:--version-script=${PROJECT_SOURCE_DIR}/src/api/sqlite3_exports.ver"
    )
    set_property(
      TARGET modern_sqlite_c_api_shared
      APPEND PROPERTY LINK_DEPENDS "${PROJECT_SOURCE_DIR}/src/api/sqlite3_exports.ver"
    )
  elseif(MINGW)
    target_link_options(
      modern_sqlite_c_api_shared
      PRIVATE
        "LINKER:--exclude-libs,ALL"
    )
  endif()
  modern_sqlite_enable_sanitizers(modern_sqlite_c_api_shared)
  modern_sqlite_enable_coverage(modern_sqlite_c_api_shared)
  modern_sqlite_enable_optimization(modern_sqlite_c_api_shared)
  modern_sqlite_enable_clang_tidy(modern_sqlite_c_api_shared)
endif()

add_executable(
  modern_sqlite_cli
  tools/modern_sqlite_cli.cpp
)
set_target_properties(
  modern_sqlite_cli
  PROPERTIES
    OUTPUT_NAME modern-sqlite
)
target_link_libraries(
  modern_sqlite_cli
  PRIVATE
    modern_sqlite::c_api
)
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(modern_sqlite_cli PRIVATE "LINKER:-no_exported_symbols")
endif()
modern_sqlite_set_project_warnings(modern_sqlite_cli PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_cli)
modern_sqlite_enable_optimization(modern_sqlite_cli)
modern_sqlite_enable_clang_tidy(modern_sqlite_cli)

add_executable(
  modern_sqlite_pgo_trainer
  tools/modern_sqlite_pgo_trainer.cpp
)
target_link_libraries(
  modern_sqlite_pgo_trainer
  PRIVATE
    modern_sqlite::c_api
)
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(modern_sqlite_pgo_trainer PRIVATE "LINKER:-no_exported_symbols")
endif()
modern_sqlite_set_project_warnings(modern_sqlite_pgo_trainer PRIVATE)
modern_sqlite_enable_sanitizers(modern_sqlite_pgo_trainer)
modern_sqlite_enable_optimization(modern_sqlite_pgo_trainer)
modern_sqlite_enable_clang_tidy(modern_sqlite_pgo_trainer)

if(MSVC AND MODERN_SQLITE_BUILD_SHARED_C_API AND _MODERN_SQLITE_PGO_MODE STREQUAL "GENERATE")
  add_executable(
    modern_sqlite_pgo_shared_trainer
    tools/modern_sqlite_pgo_trainer.cpp
  )
  target_link_libraries(
    modern_sqlite_pgo_shared_trainer
    PRIVATE
      modern_sqlite::c_api_shared
      modern_sqlite_project_options
  )
  modern_sqlite_set_project_warnings(modern_sqlite_pgo_shared_trainer PRIVATE)
endif()

if(MODERN_SQLITE_ENABLE_INSTRUMENTATION)
  target_compile_definitions(
    modern_sqlite_base
    PUBLIC
      MODERN_SQLITE_ENABLE_INSTRUMENTATION=1
  )
  target_link_libraries(
    modern_sqlite_base
    PRIVATE
      modern_sqlite::instrumentation
  )
endif()

if(MODERN_SQLITE_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)

  set(_modern_sqlite_install_targets
      modern_sqlite_project_options
      ${MODERN_SQLITE_LOWER_LAYER_TARGETS}
      modern_sqlite
      modern_sqlite_c_api
      modern_sqlite_cli
      modern_sqlite_inspect
      modern_sqlite_read_trace
  )
  if(MODERN_SQLITE_ENABLE_INSTRUMENTATION)
    list(APPEND _modern_sqlite_install_targets modern_sqlite_instrumentation)
  endif()
  if(MODERN_SQLITE_BUILD_SHARED_C_API)
    list(APPEND _modern_sqlite_install_targets modern_sqlite_c_api_shared)
  endif()

  install(
    TARGETS ${_modern_sqlite_install_targets}
    EXPORT modern_sqliteTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
  install(
    DIRECTORY "${PROJECT_SOURCE_DIR}/include/modern_sqlite"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
  install(
    EXPORT modern_sqliteTargets
    FILE modern_sqliteTargets.cmake
    NAMESPACE modern_sqlite::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/modern_sqlite"
  )
  configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/modern_sqliteConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/modern_sqliteConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/modern_sqlite"
  )
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/modern_sqliteConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
  )
  install(
    FILES
      "${CMAKE_CURRENT_BINARY_DIR}/modern_sqliteConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/modern_sqliteConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/modern_sqlite"
  )
  if(MODERN_SQLITE_BUILD_SHARED_C_API)
    set(MODERN_SQLITE_PC_LIB_NAME "${_modern_sqlite_shared_c_api_name}")
  else()
    set(MODERN_SQLITE_PC_LIB_NAME modern_sqlite_c_api)
  endif()
  if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(MODERN_SQLITE_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
    set(MODERN_SQLITE_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
  else()
    file(
      RELATIVE_PATH _modern_sqlite_pc_prefix_rel
      "${PROJECT_BINARY_DIR}/_modern_sqlite_pc_anchor/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
      "${PROJECT_BINARY_DIR}/_modern_sqlite_pc_anchor"
    )
    string(REGEX REPLACE "/$" "" _modern_sqlite_pc_prefix_rel "${_modern_sqlite_pc_prefix_rel}")
    if(NOT _modern_sqlite_pc_prefix_rel MATCHES "^\\.\\.(/\\.\\.)*$")
      message(
        FATAL_ERROR
        "Failed to compute relocatable pkg-config prefix from CMAKE_INSTALL_LIBDIR='${CMAKE_INSTALL_LIBDIR}' (got '${_modern_sqlite_pc_prefix_rel}')"
      )
    endif()
    set(MODERN_SQLITE_PC_PREFIX "\${pcfiledir}/${_modern_sqlite_pc_prefix_rel}")
    set(MODERN_SQLITE_PC_LIBDIR "\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}")
  endif()
  if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(MODERN_SQLITE_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
  else()
    set(MODERN_SQLITE_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
  endif()
  configure_file(
    "${PROJECT_SOURCE_DIR}/cmake/modern-sqlite.pc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/modern-sqlite.pc"
    @ONLY
  )
  install(
    FILES "${CMAKE_CURRENT_BINARY_DIR}/modern-sqlite.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
  )
endif()

if(MODERN_SQLITE_BUILD_TESTS)
  include(CTest)
  if(BUILD_TESTING)
    add_subdirectory(tests)
  endif()
endif()

modern_sqlite_add_format_targets()
