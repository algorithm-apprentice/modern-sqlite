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
