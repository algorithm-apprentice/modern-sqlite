include(CheckCXXCompilerFlag)

function(_modern_sqlite_probe_clang_lto out_compile_flag out_link_flags)
  set(_found FALSE)
  set(_compile_flag "")
  set(_link_flags "")

  # Prefer ThinLTO for fast parallel builds and clean cross-TU code layout.
  set(_candidates "-flto=thin|")
  if(NOT APPLE)
    list(APPEND _candidates "-flto=thin|-fuse-ld=lld")
  endif()
  list(APPEND _candidates "-flto|")
  if(NOT APPLE)
    list(APPEND _candidates "-flto|-fuse-ld=lld")
  endif()

  set(_probe_root "${CMAKE_BINARY_DIR}/CMakeFiles/modern_sqlite_clang_lto_probe")
  file(MAKE_DIRECTORY "${_probe_root}/src")
  file(WRITE "${_probe_root}/src/lib.cpp" "int modern_sqlite_lto_probe_fn(int x) { return x + 1; }\n")
  file(
    WRITE "${_probe_root}/src/main.cpp"
    "int modern_sqlite_lto_probe_fn(int x);\n"
    "int main() { return modern_sqlite_lto_probe_fn(0) == 1 ? 0 : 1; }\n"
  )

  set(_ar_line "")
  if(CMAKE_CXX_COMPILER_AR)
    set(_ar_line "set(CMAKE_AR [==[${CMAKE_CXX_COMPILER_AR}]==])\n")
  endif()
  set(_ranlib_line "")
  if(CMAKE_CXX_COMPILER_RANLIB)
    set(_ranlib_line "set(CMAKE_RANLIB [==[${CMAKE_CXX_COMPILER_RANLIB}]==])\n")
  endif()

  set(_idx 0)
  foreach(_candidate IN LISTS _candidates)
    math(EXPR _idx "${_idx} + 1")
    string(REPLACE "|" ";" _parts "${_candidate}")
    list(GET _parts 0 _cand_compile)
    list(GET _parts 1 _cand_link)

    set(_cache_var "_MODERN_SQLITE_CLANG_LTO_PROBE_${_idx}")
    if(NOT DEFINED ${_cache_var})
      set(_cand_link_cmake "\"${_cand_compile}\"")
      if(_cand_link)
        set(_cand_link_cmake "\"${_cand_compile}\" \"${_cand_link}\"")
      endif()
      file(
        WRITE "${_probe_root}/src/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(ClangLtoProbe LANGUAGES CXX)\n"
        "${_ar_line}"
        "${_ranlib_line}"
        "add_library(probe_lib STATIC lib.cpp)\n"
        "target_compile_options(probe_lib PRIVATE \"${_cand_compile}\")\n"
        "add_executable(probe_app main.cpp)\n"
        "target_compile_options(probe_app PRIVATE \"${_cand_compile}\")\n"
        "target_link_options(probe_app PRIVATE ${_cand_link_cmake})\n"
        "target_link_libraries(probe_app PRIVATE probe_lib)\n"
      )
      try_compile(
        ${_cache_var}
        PROJECT ClangLtoProbe
        SOURCE_DIR "${_probe_root}/src"
        BINARY_DIR "${_probe_root}/build_${_idx}"
        TARGET probe_app
        CMAKE_FLAGS
          "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
          "-DCMAKE_BUILD_TYPE=Release"
      )
    endif()

    if(${_cache_var})
      set(_found TRUE)
      set(_compile_flag "${_cand_compile}")
      if(_cand_link)
        set(_link_flags "${_cand_compile};${_cand_link}")
      else()
        set(_link_flags "${_cand_compile}")
      endif()
      break()
    endif()
  endforeach()

  if(NOT _found)
    message(
      FATAL_ERROR
      "MODERN_SQLITE_ENABLE_LTO with Clang requires an LLVM LTO-capable archiver and linker "
      "(such as llvm-ar + lld or Apple ld)"
    )
  endif()

  set(${out_compile_flag} "${_compile_flag}" PARENT_SCOPE)
  set(${out_link_flags} "${_link_flags}" PARENT_SCOPE)
endfunction()

function(modern_sqlite_configure_optimization)
  string(TOUPPER "${MODERN_SQLITE_PGO_MODE}" _pgo_mode)
  if(NOT _pgo_mode MATCHES "^(OFF|GENERATE|USE)$")
    message(
      FATAL_ERROR
      "Invalid MODERN_SQLITE_PGO_MODE='${MODERN_SQLITE_PGO_MODE}'. Expected OFF, GENERATE, or USE."
    )
  endif()
  set(_MODERN_SQLITE_PGO_MODE "${_pgo_mode}" CACHE INTERNAL "Normalized PGO mode")

  if(NOT MODERN_SQLITE_ENABLE_LTO AND _pgo_mode STREQUAL "OFF")
    set(_MODERN_SQLITE_PGO_DIR "" CACHE INTERNAL "Normalized PGO profile directory")
    set(_MODERN_SQLITE_MSVC_PER_CONFIG_PGD FALSE CACHE INTERNAL "Per-config MSVC PGD layout")
    return()
  endif()

  if(MODERN_SQLITE_ENABLE_COVERAGE)
    message(
      FATAL_ERROR
      "MODERN_SQLITE_ENABLE_LTO / MODERN_SQLITE_PGO_MODE cannot be combined with MODERN_SQLITE_ENABLE_COVERAGE"
    )
  endif()
  if(MODERN_SQLITE_ENABLE_ASAN OR MODERN_SQLITE_ENABLE_UBSAN OR MODERN_SQLITE_ENABLE_TSAN)
    message(
      FATAL_ERROR
      "MODERN_SQLITE_ENABLE_LTO / MODERN_SQLITE_PGO_MODE cannot be combined with sanitizers"
    )
  endif()
  if(MODERN_SQLITE_ENABLE_CLANG_TIDY)
    message(
      FATAL_ERROR
      "MODERN_SQLITE_ENABLE_LTO / MODERN_SQLITE_PGO_MODE cannot be combined with MODERN_SQLITE_ENABLE_CLANG_TIDY"
    )
  endif()

  set(_pgo_dir "")
  set(_msvc_per_config_pgd FALSE)
  if(NOT _pgo_mode STREQUAL "OFF")
    string(STRIP "${MODERN_SQLITE_PGO_PROFILE_DIR}" _raw_pgo_dir)
    if(_raw_pgo_dir STREQUAL "")
      message(
        FATAL_ERROR
        "MODERN_SQLITE_PGO_PROFILE_DIR must not be empty when MODERN_SQLITE_PGO_MODE=${_pgo_mode}"
      )
    endif()
    file(TO_CMAKE_PATH "${_raw_pgo_dir}" _pgo_dir)
    cmake_path(ABSOLUTE_PATH _pgo_dir BASE_DIRECTORY "${CMAKE_BINARY_DIR}" NORMALIZE)
    file(TO_CMAKE_PATH "${CMAKE_BINARY_DIR}" _norm_bin_dir)
    cmake_path(ABSOLUTE_PATH _norm_bin_dir NORMALIZE)
    if(MSVC AND CMAKE_CONFIGURATION_TYPES AND _pgo_dir STREQUAL _norm_bin_dir)
      # On multi-config MSVC (Visual Studio / Ninja Multi-Config), pgort140.dll
      # writes .pgc files beside the built binary in <binary_dir>/<CONFIG>/.
      set(_msvc_per_config_pgd TRUE)
    endif()
  endif()
  set(_MODERN_SQLITE_PGO_DIR "${_pgo_dir}" CACHE INTERNAL "Normalized PGO profile directory")
  set(
    _MODERN_SQLITE_MSVC_PER_CONFIG_PGD
    "${_msvc_per_config_pgd}"
    CACHE INTERNAL
    "Per-config MSVC PGD layout"
  )

  if(MSVC)
    if(NOT CMAKE_CONFIGURATION_TYPES)
      string(TOLOWER "${CMAKE_BUILD_TYPE}" _build_type_lower)
      if(_build_type_lower STREQUAL "debug")
        message(
          FATAL_ERROR
          "MODERN_SQLITE_ENABLE_LTO and MODERN_SQLITE_PGO_MODE require Release or RelWithDebInfo on MSVC (/GL conflicts with Debug /RTC1)"
        )
      endif()
    endif()
    if(_pgo_mode STREQUAL "USE")
      # MSVC link.exe /USEPROFILE runs pgomgr on the shared .pgd; serialize PGO links under Ninja.
      set_property(GLOBAL APPEND PROPERTY JOB_POOLS modern_sqlite_msvc_pgo_link=1)
    endif()
  elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(MODERN_SQLITE_ENABLE_LTO)
      if(MINGW)
        message(
          FATAL_ERROR
          "MODERN_SQLITE_ENABLE_LTO with MinGW GCC is unsupported due to upstream PE-COFF "
          "LTO section-name collisions on large std::variant symbols (GCC PR93967). "
          "Use MODERN_SQLITE_PGO_MODE=GENERATE/USE with MODERN_SQLITE_ENABLE_LTO=OFF on MinGW GCC, "
          "MSVC on Windows, or GCC/Clang LTO on Linux/macOS."
        )
      endif()
      check_cxx_compiler_flag("-flto=auto" _MODERN_SQLITE_GCC_HAS_FLTO_AUTO)
      if(CMAKE_CXX_COMPILER_AR)
        set(CMAKE_AR "${CMAKE_CXX_COMPILER_AR}" PARENT_SCOPE)
      endif()
      if(CMAKE_CXX_COMPILER_RANLIB)
        set(CMAKE_RANLIB "${CMAKE_CXX_COMPILER_RANLIB}" PARENT_SCOPE)
      endif()
    endif()
    if(_pgo_mode STREQUAL "GENERATE")
      check_cxx_compiler_flag("-fprofile-update=atomic" _MODERN_SQLITE_GCC_HAS_ATOMIC_PGO)
    endif()
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if(MODERN_SQLITE_ENABLE_LTO)
      _modern_sqlite_probe_clang_lto(_clang_lto_compile _clang_lto_link)
      set(
        _MODERN_SQLITE_CLANG_LTO_COMPILE
        "${_clang_lto_compile}"
        CACHE INTERNAL
        "Verified Clang LTO compile flag"
      )
      set(
        _MODERN_SQLITE_CLANG_LTO_LINK
        "${_clang_lto_link}"
        CACHE INTERNAL
        "Verified Clang LTO link flags"
      )
      if(CMAKE_CXX_COMPILER_AR)
        set(CMAKE_AR "${CMAKE_CXX_COMPILER_AR}" PARENT_SCOPE)
      endif()
      if(CMAKE_CXX_COMPILER_RANLIB)
        set(CMAKE_RANLIB "${CMAKE_CXX_COMPILER_RANLIB}" PARENT_SCOPE)
      endif()
    endif()
  else()
    message(
      FATAL_ERROR
      "MODERN_SQLITE_ENABLE_LTO / MODERN_SQLITE_PGO_MODE supports MSVC, GCC, and Clang"
    )
  endif()

  if(_pgo_mode STREQUAL "GENERATE")
    file(MAKE_DIRECTORY "${_pgo_dir}")
    if(MSVC AND NOT _msvc_per_config_pgd)
      file(TO_CMAKE_PATH "${CMAKE_BINARY_DIR}" _norm_bin_dir)
      cmake_path(ABSOLUTE_PATH _norm_bin_dir NORMALIZE)
      if(NOT _pgo_dir STREQUAL _norm_bin_dir)
        message(
          STATUS
          "MSVC PGO custom profile dir '${_pgo_dir}': set VCPROFILE_PATH=\"${_pgo_dir}\" "
          "when running modern_sqlite_pgo_trainer so pgort140.dll writes .pgc files beside the .pgd"
        )
      endif()
    endif()
  elseif(_pgo_mode STREQUAL "USE")
    if(MSVC)
      if(_msvc_per_config_pgd)
        set(_found_any_pgd FALSE)
        foreach(_cfg IN LISTS CMAKE_CONFIGURATION_TYPES)
          string(TOLOWER "${_cfg}" _cfg_lower)
          if(_cfg_lower STREQUAL "debug")
            continue()
          endif()
          if(
            EXISTS "${_pgo_dir}/${_cfg}/modern_sqlite_exe.pgd"
            OR EXISTS "${_pgo_dir}/${_cfg}/modern_sqlite_shared.pgd"
          )
            set(_found_any_pgd TRUE)
          endif()
        endforeach()
        if(NOT _found_any_pgd)
          message(
            FATAL_ERROR
            "MODERN_SQLITE_PGO_MODE=USE found no modern_sqlite_exe.pgd or modern_sqlite_shared.pgd "
            "under '${_pgo_dir}/<Config>/'. Configure with MODERN_SQLITE_PGO_MODE=GENERATE, "
            "build and run modern_sqlite_pgo_trainer first."
          )
        endif()
      else()
        set(_exe_pgd "${_pgo_dir}/modern_sqlite_exe.pgd")
        set(_shared_pgd "${_pgo_dir}/modern_sqlite_shared.pgd")
        if(NOT EXISTS "${_exe_pgd}" AND NOT EXISTS "${_shared_pgd}")
          message(
            FATAL_ERROR
            "MODERN_SQLITE_PGO_MODE=USE requires '${_exe_pgd}' (and/or '${_shared_pgd}'). "
            "Configure with MODERN_SQLITE_PGO_MODE=GENERATE, build and run modern_sqlite_pgo_trainer first."
          )
        endif()
      endif()
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      file(GLOB_RECURSE _gcda_files "${_pgo_dir}/*.gcda")
      if(NOT _gcda_files)
        message(
          FATAL_ERROR
          "MODERN_SQLITE_PGO_MODE=USE found no .gcda files in '${_pgo_dir}'. "
          "Configure with MODERN_SQLITE_PGO_MODE=GENERATE, build and run modern_sqlite_pgo_trainer first."
        )
      endif()
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      if(EXISTS "${_pgo_dir}" AND NOT IS_DIRECTORY "${_pgo_dir}")
        set(_clang_profdata "${_pgo_dir}")
      elseif(EXISTS "${_pgo_dir}/default.profdata")
        set(_clang_profdata "${_pgo_dir}/default.profdata")
      else()
        message(
          FATAL_ERROR
          "MODERN_SQLITE_PGO_MODE=USE requires a merged .profdata file at "
          "'${_pgo_dir}/default.profdata' (or set MODERN_SQLITE_PGO_PROFILE_DIR to the .profdata file). "
          "Run modern_sqlite_pgo_trainer and merge profiles with: "
          "llvm-profdata merge -output=\"${_pgo_dir}/default.profdata\" \"${_pgo_dir}\"/*.profraw"
        )
      endif()
      set(
        _MODERN_SQLITE_CLANG_PROFDATA
        "${_clang_profdata}"
        CACHE INTERNAL
        "Resolved Clang PGO profdata file"
      )
    endif()
  endif()
endfunction()

function(modern_sqlite_enable_optimization target)
  set(_pgo_mode "${_MODERN_SQLITE_PGO_MODE}")
  set(_pgo_dir "${_MODERN_SQLITE_PGO_DIR}")
  if(NOT MODERN_SQLITE_ENABLE_LTO AND _pgo_mode STREQUAL "OFF")
    return()
  endif()

  get_target_property(_target_type "${target}" TYPE)

  if(MSVC)
    target_compile_options(
      "${target}"
      PRIVATE
        "$<$<AND:$<COMPILE_LANGUAGE:CXX,C>,$<NOT:$<CONFIG:Debug>>>:/GL>"
    )
    if(_target_type STREQUAL "STATIC_LIBRARY")
      set_property(
        TARGET "${target}"
        APPEND
        PROPERTY STATIC_LIBRARY_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:/LTCG>"
      )
      if(target STREQUAL "modern_sqlite_base")
        target_link_options(
          "${target}"
          PUBLIC
            "$<BUILD_INTERFACE:$<$<NOT:$<CONFIG:Debug>>:/LTCG;/INCREMENTAL:NO>>"
        )
      endif()
    elseif(_target_type STREQUAL "SHARED_LIBRARY")
      target_link_options(
        "${target}"
        PRIVATE
          "$<$<NOT:$<CONFIG:Debug>>:/LTCG;/INCREMENTAL:NO;/OPT:REF;/OPT:ICF>"
      )
      if(_pgo_mode STREQUAL "GENERATE" AND target STREQUAL "modern_sqlite_c_api_shared")
        if(_MODERN_SQLITE_MSVC_PER_CONFIG_PGD)
          set(_gen_pgd "$<TARGET_FILE_DIR:modern_sqlite_c_api_shared>/modern_sqlite_shared.pgd")
        else()
          set(_gen_pgd "${_pgo_dir}/modern_sqlite_shared.pgd")
        endif()
        target_link_options(
          "${target}"
          PRIVATE
            "$<$<NOT:$<CONFIG:Debug>>:/GENPROFILE:PGD=${_gen_pgd}>"
        )
      elseif(_pgo_mode STREQUAL "USE")
        if(_MODERN_SQLITE_MSVC_PER_CONFIG_PGD)
          set(_used_any FALSE)
          foreach(_cfg IN LISTS CMAKE_CONFIGURATION_TYPES)
            string(TOLOWER "${_cfg}" _cfg_lower)
            if(_cfg_lower STREQUAL "debug")
              continue()
            endif()
            set(_cfg_pgd "${_pgo_dir}/${_cfg}/modern_sqlite_shared.pgd")
            if(EXISTS "${_cfg_pgd}")
              set(_used_any TRUE)
              target_link_options(
                "${target}"
                PRIVATE
                  "$<$<CONFIG:${_cfg}>:/USEPROFILE:PGD=${_cfg_pgd}>"
              )
            endif()
          endforeach()
          if(_used_any)
            set_property(TARGET "${target}" PROPERTY JOB_POOL_LINK modern_sqlite_msvc_pgo_link)
          endif()
        else()
          set(_shared_pgd "${_pgo_dir}/modern_sqlite_shared.pgd")
          if(EXISTS "${_shared_pgd}")
            set_property(TARGET "${target}" PROPERTY JOB_POOL_LINK modern_sqlite_msvc_pgo_link)
            target_link_options(
              "${target}"
              PRIVATE
                "$<$<NOT:$<CONFIG:Debug>>:/USEPROFILE:PGD=${_shared_pgd}>"
            )
          endif()
        endif()
      endif()
    elseif(_target_type STREQUAL "EXECUTABLE")
      target_link_options(
        "${target}"
        PRIVATE
          "$<$<NOT:$<CONFIG:Debug>>:/LTCG;/INCREMENTAL:NO;/OPT:REF;/OPT:ICF>"
      )
      if(_pgo_mode STREQUAL "GENERATE" AND target STREQUAL "modern_sqlite_pgo_trainer")
        if(_MODERN_SQLITE_MSVC_PER_CONFIG_PGD)
          set(_gen_pgd "$<TARGET_FILE_DIR:modern_sqlite_pgo_trainer>/modern_sqlite_exe.pgd")
        else()
          set(_gen_pgd "${_pgo_dir}/modern_sqlite_exe.pgd")
        endif()
        target_link_options(
          "${target}"
          PRIVATE
            "$<$<NOT:$<CONFIG:Debug>>:/GENPROFILE:PGD=${_gen_pgd}>"
        )
      elseif(_pgo_mode STREQUAL "USE")
        if(_MODERN_SQLITE_MSVC_PER_CONFIG_PGD)
          set(_used_any FALSE)
          foreach(_cfg IN LISTS CMAKE_CONFIGURATION_TYPES)
            string(TOLOWER "${_cfg}" _cfg_lower)
            if(_cfg_lower STREQUAL "debug")
              continue()
            endif()
            set(_cfg_pgd "${_pgo_dir}/${_cfg}/modern_sqlite_exe.pgd")
            if(EXISTS "${_cfg_pgd}")
              set(_used_any TRUE)
              target_link_options(
                "${target}"
                PRIVATE
                  "$<$<CONFIG:${_cfg}>:/USEPROFILE:PGD=${_cfg_pgd}>"
              )
            endif()
          endforeach()
          if(_used_any)
            set_property(TARGET "${target}" PROPERTY JOB_POOL_LINK modern_sqlite_msvc_pgo_link)
          endif()
        else()
          set(_exe_pgd "${_pgo_dir}/modern_sqlite_exe.pgd")
          if(EXISTS "${_exe_pgd}")
            set_property(TARGET "${target}" PROPERTY JOB_POOL_LINK modern_sqlite_msvc_pgo_link)
            target_link_options(
              "${target}"
              PRIVATE
                "$<$<NOT:$<CONFIG:Debug>>:/USEPROFILE:PGD=${_exe_pgd}>"
            )
          endif()
        endif()
      endif()
    endif()
    return()
  endif()

  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(MODERN_SQLITE_ENABLE_LTO)
      if(_MODERN_SQLITE_GCC_HAS_FLTO_AUTO)
        set(_gcc_lto_flag "-flto=auto")
      else()
        set(_gcc_lto_flag "-flto")
      endif()
      target_compile_options("${target}" PRIVATE "${_gcc_lto_flag}")
      if(_target_type STREQUAL "STATIC_LIBRARY")
        if(target STREQUAL "modern_sqlite_base")
          target_link_options("${target}" PUBLIC "$<BUILD_INTERFACE:${_gcc_lto_flag}>")
        endif()
      else()
        target_link_options("${target}" PRIVATE "${_gcc_lto_flag}")
      endif()
    endif()

    if(_pgo_mode STREQUAL "GENERATE")
      target_compile_options(
        "${target}"
        PRIVATE
          "-fprofile-generate=${_pgo_dir}"
      )
      if(_MODERN_SQLITE_GCC_HAS_ATOMIC_PGO)
        target_compile_options("${target}" PRIVATE "-fprofile-update=atomic")
      endif()
      if(_target_type STREQUAL "STATIC_LIBRARY")
        if(target STREQUAL "modern_sqlite_base")
          target_link_options(
            "${target}"
            PUBLIC
              "$<BUILD_INTERFACE:-fprofile-generate=${_pgo_dir}>"
          )
        endif()
      else()
        target_link_options(
          "${target}"
          PRIVATE
            "-fprofile-generate=${_pgo_dir}"
        )
      endif()
    elseif(_pgo_mode STREQUAL "USE")
      target_compile_options(
        "${target}"
        PRIVATE
          "-fprofile-use=${_pgo_dir}"
          "-fprofile-correction"
      )
      if(_target_type STREQUAL "STATIC_LIBRARY")
        if(target STREQUAL "modern_sqlite_base")
          target_link_options(
            "${target}"
            PUBLIC
              "$<BUILD_INTERFACE:-fprofile-use=${_pgo_dir}>"
          )
        endif()
      else()
        target_link_options(
          "${target}"
          PRIVATE
            "-fprofile-use=${_pgo_dir}"
        )
      endif()
    endif()
    return()
  endif()

  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if(MODERN_SQLITE_ENABLE_LTO)
      target_compile_options("${target}" PRIVATE "${_MODERN_SQLITE_CLANG_LTO_COMPILE}")
      if(_target_type STREQUAL "STATIC_LIBRARY")
        if(target STREQUAL "modern_sqlite_base")
          target_link_options(
            "${target}"
            PUBLIC
              "$<BUILD_INTERFACE:${_MODERN_SQLITE_CLANG_LTO_LINK}>"
          )
        endif()
      else()
        target_link_options("${target}" PRIVATE ${_MODERN_SQLITE_CLANG_LTO_LINK})
      endif()
    endif()

    if(_pgo_mode STREQUAL "GENERATE")
      target_compile_options(
        "${target}"
        PRIVATE
          "-fprofile-generate=${_pgo_dir}"
      )
      if(_target_type STREQUAL "STATIC_LIBRARY")
        if(target STREQUAL "modern_sqlite_base")
          target_link_options(
            "${target}"
            PUBLIC
              "$<BUILD_INTERFACE:-fprofile-generate=${_pgo_dir}>"
          )
        endif()
      else()
        target_link_options(
          "${target}"
          PRIVATE
            "-fprofile-generate=${_pgo_dir}"
        )
      endif()
    elseif(_pgo_mode STREQUAL "USE")
      target_compile_options(
        "${target}"
        PRIVATE
          "-fprofile-use=${_MODERN_SQLITE_CLANG_PROFDATA}"
          "-Wno-profile-instr-unprofiled"
          "-Wno-profile-instr-out-of-date"
      )
    endif()
  endif()
endfunction()
