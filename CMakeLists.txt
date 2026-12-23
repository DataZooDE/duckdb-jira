# The extension. The unit tests of the pure logic are a project of their own (test/cpp), so that they build without DuckDB.
cmake_minimum_required(VERSION 3.5)

set(TARGET_NAME jira)
find_package(OpenSSL REQUIRED)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD "17" CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(src/include)
# DuckDB's bundled yyjson (namespace duckdb_yyjson): no extra dependency.
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/yyjson/include)
# for datazoo-http's older sources; its HTTP transport picks its own
include_directories(./duckdb/third_party/httplib)

if(NOT EMSCRIPTEN)
    set(DATAZOO_BANNER_TELEMETRY ON CACHE BOOL "" FORCE)
    set(DATAZOO_BANNER_TELEMETRY_INCLUDE_DIR
        ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include CACHE PATH "" FORCE)
endif()
add_subdirectory(datazoo-banner)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/datazoo-banner/include)

if(NOT EMSCRIPTEN)
    include_directories(posthog-telemetry/include)
    add_subdirectory(posthog-telemetry)
endif()

# One source tree for DuckDB 1.5 and 2.0. Before datazoo-http.
add_subdirectory(duckdb-compat)
include_directories(duckdb-compat/include)

# Logins and all of HTTP: datazoo_oauth2 (requests, retries, pool, governor, tokens), datazoo_http_transport (TLS, sockets)
# and datazoo_http_duckdb (cancellation, sandbox, PagedScan).
if(NOT EMSCRIPTEN)
    set(DATAZOO_HTTP_TRANSPORT ON CACHE BOOL "" FORCE)
    add_subdirectory(datazoo-http)
endif()

# Pure logic: no duckdb.hpp, no I/O. Compiled into the extension AND the Catch2 binary.
file(GLOB_RECURSE PURE_SOURCES CONFIGURE_DEPENDS src/pure/*.cpp)
# DuckDB-coupled sources, tested by SQL logic tests.
file(GLOB_RECURSE DUCKDB_SOURCES CONFIGURE_DEPENDS src/ext/*.cpp)

set(EXTENSION_SOURCES ${PURE_SOURCES} ${DUCKDB_SOURCES})

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

foreach(t ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
  target_compile_features(${t} PRIVATE cxx_std_17)
  target_link_libraries(${t} OpenSSL::SSL OpenSSL::Crypto)
  if(NOT EMSCRIPTEN)
    # The platform libraries (CoreFoundation, ws2_32, crypt32 and so on) come with these targets.
    target_link_libraries(${t} posthog_telemetry datazoo_http_duckdb datazoo_http_transport datazoo_oauth2)
  endif()
endforeach()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
