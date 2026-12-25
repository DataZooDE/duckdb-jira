#include "jira_recent.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

//! Until its package is built (docs/design/writes.md, 5): nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: not built yet: package 6");
}

} // namespace

void RecentIssues::Remember(const std::vector<std::string> &, TimePoint) {
	NotBuilt();
}

std::vector<std::string> RecentIssues::Of(TimePoint) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
