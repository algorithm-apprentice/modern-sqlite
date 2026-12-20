function(modern_sqlite_add_format_targets)
  find_program(MODERN_SQLITE_CLANG_FORMAT_EXECUTABLE NAMES clang-format)
  if(NOT MODERN_SQLITE_CLANG_FORMAT_EXECUTABLE)
    foreach(target IN ITEMS format check-format)
      add_custom_target(
        "${target}"
        COMMAND
          "${CMAKE_COMMAND}"
          -DTOOL=clang-format
          -P "${PROJECT_SOURCE_DIR}/cmake/MissingTool.cmake"
        VERBATIM
      )
    endforeach()
    return()
  endif()

  add_custom_target(
    format
    COMMAND
      "${CMAKE_COMMAND}"
      "-DCLANG_FORMAT=${MODERN_SQLITE_CLANG_FORMAT_EXECUTABLE}"
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DMODE=format"
      -P "${PROJECT_SOURCE_DIR}/cmake/RunClangFormat.cmake"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "Formatting C/C++ sources"
    VERBATIM
  )
  add_custom_target(
    check-format
    COMMAND
      "${CMAKE_COMMAND}"
      "-DCLANG_FORMAT=${MODERN_SQLITE_CLANG_FORMAT_EXECUTABLE}"
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DMODE=check"
      -P "${PROJECT_SOURCE_DIR}/cmake/RunClangFormat.cmake"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "Checking C/C++ source formatting"
    VERBATIM
  )
endfunction()
