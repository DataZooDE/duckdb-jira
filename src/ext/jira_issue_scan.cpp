#include "jira_issue_scan.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 1E)";

unique_ptr<IssueScanBind> BindIssues(ClientContext &, const Attached &) {
	throw NotImplementedException(NOT_YET);
}

TableFunction IssueScan() {
	throw NotImplementedException(NOT_YET);
}

} // namespace jira
} // namespace duckdb
