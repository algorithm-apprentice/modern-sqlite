if(NOT DEFINED CLANG_FORMAT OR CLANG_FORMAT STREQUAL "")
  message(FATAL_ERROR "RunClangFormat.cmake requires -DCLANG_FORMAT=<path>")
endif()
if(NOT DEFINED SOURCE_DIR OR SOURCE_DIR STREQUAL "")
  message(FATAL_ERROR "RunClangFormat.cmake requires -DSOURCE_DIR=<path>")
endif()
if(NOT DEFINED MODE OR NOT MODE MATCHES "^(format|check)$")
  message(FATAL_ERROR "RunClangFormat.cmake requires -DMODE=format or -DMODE=check")
endif()

get_filename_component(_source_dir "${SOURCE_DIR}" ABSOLUTE)

set(_roots include src tests tools examples benchmarks)
set(_files)
foreach(_dir IN LISTS _roots)
  if(IS_DIRECTORY "${_source_dir}/${_dir}")
    file(
      GLOB_RECURSE _found
      RELATIVE "${_source_dir}"
      "${_source_dir}/${_dir}/*.cpp"
      "${_source_dir}/${_dir}/*.hpp"
      "${_source_dir}/${_dir}/*.c"
      "${_source_dir}/${_dir}/*.h"
    )
    list(APPEND _files ${_found})
  endif()
endforeach()

list(LENGTH _files _total)
if(_total EQUAL 0)
  message(FATAL_ERROR "RunClangFormat.cmake found zero C/C++ files under '${_source_dir}'")
endif()
list(SORT _files)
list(REMOVE_DUPLICATES _files)
list(LENGTH _files _total)

if(MODE STREQUAL "format")
  set(_flags -i)
else()
  set(_flags --dry-run --Werror)
endif()

# Run in bounded batches to stay safely below Windows 32 KB command-line limits.
set(_batch_size 64)
set(_offset 0)
while(_offset LESS _total)
  math(EXPR _remaining "${_total} - ${_offset}")
  if(_remaining LESS _batch_size)
    set(_count ${_remaining})
  else()
    set(_count ${_batch_size})
  endif()
  list(SUBLIST _files ${_offset} ${_count} _batch)
  execute_process(
    COMMAND "${CLANG_FORMAT}" ${_flags} ${_batch}
    WORKING_DIRECTORY "${_source_dir}"
    RESULT_VARIABLE _rc
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "clang-format failed with exit code ${_rc}")
  endif()
  math(EXPR _offset "${_offset} + ${_count}")
endwhile()
