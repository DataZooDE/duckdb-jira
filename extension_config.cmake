# Force C++17 for the whole build (DuckDB caches C++11; see duckdb-sharepoint for the GCC weak/strong symbol and MSVC fmt
# breakages this avoids).
set(CMAKE_CXX_STANDARD 17 CACHE STRING "C++ standard to enforce" FORCE)
set(CMAKE_CXX_STANDARD_REQUIRED ON CACHE BOOL "" FORCE)

# The version is named once, in the source: jira_version() and the footer of the built file say the same. The community
# build and a release tag change nothing about it (docs/release.md).
set(JIRA_VERSION_FILE ${CMAKE_CURRENT_LIST_DIR}/src/ext/jira_extension.cpp)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${JIRA_VERSION_FILE})
file(STRINGS ${JIRA_VERSION_FILE} JIRA_VERSION_LINE REGEX "JIRA_VERSION = ")
if(NOT JIRA_VERSION_LINE MATCHES "\"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
    message(FATAL_ERROR "no version in ${JIRA_VERSION_FILE}")
endif()
set(JIRA_EXTENSION_VERSION ${CMAKE_MATCH_1})
message(STATUS "jira extension version: ${JIRA_EXTENSION_VERSION}")

duckdb_extension_load(jira
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    EXTENSION_VERSION "${JIRA_EXTENSION_VERSION}"
)
# json: the SQL tests read the mock's request log with read_json, and rich text columns can be JSON.
duckdb_extension_load(json)
# icu: session time zones (linked by default on 2.0 only).
duckdb_extension_load(icu)
# parquet: the stories export Jira tables.
duckdb_extension_load(parquet)
