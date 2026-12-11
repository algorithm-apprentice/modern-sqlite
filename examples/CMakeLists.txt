cmake_minimum_required(VERSION 3.25)

project(modern_sqlite_examples LANGUAGES C CXX)

find_package(modern_sqlite CONFIG REQUIRED)

add_executable(cpp23_embedded_quickstart cpp23_embedded_quickstart.cpp)
target_link_libraries(cpp23_embedded_quickstart PRIVATE modern_sqlite::modern_sqlite)
target_compile_features(cpp23_embedded_quickstart PRIVATE cxx_std_23)
set_target_properties(
  cpp23_embedded_quickstart
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

add_executable(c11_embedded_quickstart c11_embedded_quickstart.c)
if(TARGET modern_sqlite::c_api_shared)
  target_link_libraries(c11_embedded_quickstart PRIVATE modern_sqlite::c_api_shared)
else()
  target_link_libraries(c11_embedded_quickstart PRIVATE modern_sqlite::c_api)
endif()
set_target_properties(
  c11_embedded_quickstart
  PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
