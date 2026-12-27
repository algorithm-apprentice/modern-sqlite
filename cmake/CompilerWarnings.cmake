function(modern_sqlite_set_project_warnings target scope)
  if(MSVC)
    set(warnings /W4 /permissive-)
    if(MODERN_SQLITE_WARNINGS_AS_ERRORS)
      list(APPEND warnings /WX)
    endif()
  else()
    set(
      warnings
      -Wall
      -Wextra
      -Wpedantic
      -Wcast-align
      -Wconversion
      -Wdouble-promotion
      -Wformat=2
      -Wimplicit-fallthrough
      -Wnon-virtual-dtor
      -Wnull-dereference
      -Wold-style-cast
      -Woverloaded-virtual
      -Wshadow
      -Wsign-conversion
    )
    if(MODERN_SQLITE_WARNINGS_AS_ERRORS)
      list(APPEND warnings -Werror)
    endif()
    if(
      CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
      AND (MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
    )
      # GCC -O1 with sanitizer barriers (especially TSan) blocks dead-branch
      # elimination after explicit null/engagement guards (GCC PR105562);
      # non-sanitizer GCC Release builds continue to enforce these as -Werror.
      list(
        APPEND warnings
        -Wno-maybe-uninitialized
        -Wno-null-dereference
        -Wno-array-bounds
        -Wno-stringop-overread
      )
    endif()
    if(
      CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
      AND DEFINED _MODERN_SQLITE_PGO_MODE
      AND _MODERN_SQLITE_PGO_MODE STREQUAL "USE"
    )
      # GCC -fprofile-use jump-threading/value-profiling clones unreachable
      # paths that trigger middle-end false positives after explicit guards.
      list(
        APPEND warnings
        -Wno-missing-profile
        -Wno-array-bounds
        -Wno-stringop-overread
        -Wno-null-dereference
      )
    endif()
  endif()

  target_compile_options("${target}" "${scope}" ${warnings})
endfunction()

function(modern_sqlite_set_stack_frame_limit target release_bytes debug_bytes)
  if(
    MSVC
    OR MODERN_SQLITE_ENABLE_ASAN
    OR MODERN_SQLITE_ENABLE_UBSAN
    OR MODERN_SQLITE_ENABLE_TSAN
    OR MODERN_SQLITE_ENABLE_COVERAGE
    OR MODERN_SQLITE_ENABLE_LTO
    OR (DEFINED _MODERN_SQLITE_PGO_MODE AND NOT _MODERN_SQLITE_PGO_MODE STREQUAL "OFF")
  )
    return()
  endif()
  target_compile_options(
    "${target}"
    PRIVATE
      "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-Wframe-larger-than=${release_bytes}>"
      "$<$<NOT:$<CONFIG:Release,RelWithDebInfo,MinSizeRel>>:-Wframe-larger-than=${debug_bytes}>"
  )
endfunction()
