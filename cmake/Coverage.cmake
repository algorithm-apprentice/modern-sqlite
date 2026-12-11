function(modern_sqlite_enable_coverage target)
  if(NOT MODERN_SQLITE_ENABLE_COVERAGE)
    return()
  endif()

  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(
      FATAL_ERROR
      "MODERN_SQLITE_ENABLE_COVERAGE requires Clang or AppleClang (for llvm-cov source-based coverage)"
    )
  endif()

  target_compile_options(
    "${target}"
    PRIVATE
      -fprofile-instr-generate
      -fcoverage-mapping
  )
  target_link_options(
    "${target}"
    PUBLIC
      "$<BUILD_INTERFACE:-fprofile-instr-generate>"
  )
endfunction()
