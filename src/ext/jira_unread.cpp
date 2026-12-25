// Stubs: package S9 of docs/design/sync.md.
#include "jira_unread.hpp"

namespace duckdb {
namespace jira {

shared_ptr<UnreadIssues> UnreadIssues::Of(ClientContext &) {
	return make_shared_ptr<UnreadIssues>();
}

void UnreadIssues::Add(const std::vector<std::string> &) {
}

std::set<std::string> UnreadIssues::Take() {
	return {};
}

} // namespace jira
} // namespace duckdb
