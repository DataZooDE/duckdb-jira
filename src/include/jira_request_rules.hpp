// Which paths jira_request may send, by what a catalog may do (duckdb-layer.md §2). No DuckDB.
#pragma once

#include <string>

namespace duckdb {
namespace jira {

enum class Access { READ_ONLY, WRITABLE, ALLOW_DELETE };

//! Empty: the path may be used at all.
std::string PathMistake(const std::string &path);
bool MaySend(Access access, const std::string &method, const std::string &path);

} // namespace jira
} // namespace duckdb
