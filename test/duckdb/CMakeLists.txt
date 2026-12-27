# What a Site promises to the other packages, in a DuckDB that is built already: threads, lifetime, changed secrets,
# interrupts. The extension's sources are compiled again, so that a sanitizer sees them. See run.sh.
cmake_minimum_required(VERSION 3.15)
project(jira_duckdb_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(DUCKDB_SOURCE ${ROOT}/duckdb CACHE PATH "DuckDB source tree")
set(DUCKDB_BUILD ${ROOT}/build/release CACHE PATH "Where its static libraries are; searched recursively")
set(SANITIZE "" CACHE STRING "address,undefined or thread; for our own sources, DuckDB itself is as it was built")

if(SANITIZE)
  add_compile_options(-fsanitize=${SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${SANITIZE})
  add_compile_definitions(JIRA_SANITIZED) # it holds freed memory back: limits of memory say nothing
endif()

if(EXISTS "${DUCKDB_SOURCE}/src/include/duckdb/common/serializer/async_task_queue.hpp")
  set(DUCKDB_2 1)
  set(HTTPLIB ${DUCKDB_SOURCE}/third_party/httplib)
else()
  set(DUCKDB_2 0)
  set(HTTPLIB ${ROOT}/datazoo-http/third_party/httplib)
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Catch2 3 CONFIG REQUIRED)

file(GLOB_RECURSE DUCKDB_LIBS "${DUCKDB_BUILD}/libduckdb_*.a")
# only DuckDB itself and its third parties, not extensions
list(FILTER DUCKDB_LIBS EXCLUDE REGEX "/extension/|jemalloc")
# but for the functions that the SQL of the internal connection calls (chr, current_setting)
file(GLOB_RECURSE CORE_FUNCTIONS "${DUCKDB_BUILD}/libcore_functions_extension.a")
# 2.0 only: what loads an extension from a file, for the hidden tests with DuckLake
file(GLOB_RECURSE LOADABLE "${DUCKDB_BUILD}/libduckdb_loadable_extensions.a")
file(GLOB THIRD_PARTY "${DUCKDB_SOURCE}/third_party/*/include")
file(GLOB LOADER "${DUCKDB_SOURCE}/extension/loader/dummy_static_extension_loader.cpp") # 1.5 only

file(GLOB SOURCES CONFIGURE_DEPENDS ${ROOT}/src/pure/*.cpp ${ROOT}/src/ext/*.cpp test_*.cpp)
# the entry point brings telemetry and the banner; the test names the version itself
list(FILTER SOURCES EXCLUDE REGEX "/jira_extension.cpp$")
file(GLOB HTTP ${ROOT}/datazoo-http/src/http/*.cpp ${ROOT}/datazoo-http/src/http_duckdb/*.cpp
  ${ROOT}/datazoo-http/src/oauth2/*.cpp)
# as in DATAZOO_OAUTH2_PURE_SOURCES: what the logins need of the old files
foreach(source types browser callback_handler url_pure)
  list(APPEND HTTP ${ROOT}/datazoo-http/src/oauth2_${source}.cpp)
endforeach()

add_executable(jira_duckdb_tests ${SOURCES} ${HTTP} ${LOADER})
target_include_directories(jira_duckdb_tests PRIVATE ${ROOT}/src/include)
target_include_directories(jira_duckdb_tests SYSTEM PRIVATE ${ROOT}/datazoo-http/src/include ${ROOT}/duckdb-compat/include
  ${DUCKDB_SOURCE}/src/include ${HTTPLIB} ${THIRD_PARTY}
  ${DUCKDB_SOURCE}/extension/core_functions/include)
target_compile_definitions(jira_duckdb_tests PRIVATE DATAZOO_HTTP_DUCKDB_2=${DUCKDB_2})
# DuckDB's libraries need each other; Apple's linker looks through all of them anyway and does not know the group
if(APPLE)
  set(SYSTEM_LIBS "-framework CoreFoundation" "-framework CoreServices" "-framework Security")
else()
  set(GROUP -Wl,--start-group)
  set(END_GROUP -Wl,--end-group)
endif()
target_link_libraries(jira_duckdb_tests PRIVATE Catch2::Catch2WithMain
  ${GROUP} ${CORE_FUNCTIONS} ${LOADABLE} ${DUCKDB_LIBS} ${END_GROUP} OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS} ${SYSTEM_LIBS})
