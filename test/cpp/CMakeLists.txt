# Unit tests of the pure logic (src/pure): no DuckDB build, no network. A project of its own, apart from the extension's
# build in the root: `make unit_test`.
cmake_minimum_required(VERSION 3.15)
project(jira_unit_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(JIRA_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

option(JIRA_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
if(JIRA_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# The yyjson that DuckDB bundles (namespace duckdb_yyjson): the extension uses the same one.
find_path(JIRA_YYJSON_DIR include/yyjson.hpp NO_DEFAULT_PATH PATHS ${JIRA_ROOT}/duckdb/third_party/yyjson)
if(NOT JIRA_YYJSON_DIR)
  message(FATAL_ERROR "Set -DJIRA_YYJSON_DIR=<a DuckDB checkout>/third_party/yyjson")
endif()

find_package(Catch2 3 CONFIG REQUIRED)

add_library(jira_yyjson STATIC ${JIRA_YYJSON_DIR}/yyjson.cpp)
target_include_directories(jira_yyjson SYSTEM PUBLIC ${JIRA_YYJSON_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/shim)

file(GLOB PURE_SOURCES CONFIGURE_DEPENDS ${JIRA_ROOT}/src/pure/*.cpp)
# datazoo-http's requests and retries: no DuckDB, no sockets.
set(JIRA_DATAZOO_HTTP ${JIRA_ROOT}/datazoo-http/src)
foreach(source request exchange governor pool)
  list(APPEND PURE_SOURCES ${JIRA_DATAZOO_HTTP}/http/${source}.cpp)
endforeach()
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS test_*.cpp)
add_executable(jira_unit_tests ${PURE_SOURCES} ${TEST_SOURCES})
target_include_directories(jira_unit_tests PRIVATE ${JIRA_ROOT}/src/include ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(jira_unit_tests SYSTEM PRIVATE ${JIRA_DATAZOO_HTTP}/include)
# datazoo-http's structs may get more members; the tests name only the first ones.
target_compile_options(jira_unit_tests PRIVATE -Wall -Wextra -Werror -Wno-missing-field-initializers)
target_link_libraries(jira_unit_tests PRIVATE jira_yyjson Catch2::Catch2WithMain)
