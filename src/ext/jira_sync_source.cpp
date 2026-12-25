// Stubs: package S5 of docs/design/sync.md.
#include "jira_sync_source.hpp"

namespace duckdb {
namespace jira {

SyncStart BeginSync(ClientContext &, const Attached &, const string &, const JqlParts &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

void ListIssueIds(ClientContext &, const SyncStart &, const ProjectScope &, const JqlParts &,
                  const std::function<void(const std::vector<std::string> &ids)> &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

std::map<string, FoundIssue> FetchExisting(ClientContext &, const SyncStart &, const vector<string> &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

std::set<string> FindReconciled(ClientContext &, const SyncStart &, const ProjectScope &, const JqlParts &,
                                const vector<string> &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

std::map<string, SeenProject> ProjectsNow(ClientContext &, const SyncStart &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

} // namespace jira
} // namespace duckdb
