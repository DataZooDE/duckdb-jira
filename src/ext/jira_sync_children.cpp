// Stubs: package S8 of docs/design/sync.md.
#include "jira_sync.hpp"

namespace duckdb {
namespace jira {

void ReadChildRows(Internal &, const SyncCall &, const std::vector<std::string> &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

std::vector<std::string> LinkedToGone(Internal &, const SyncTarget &, const std::vector<std::string> &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

} // namespace jira
} // namespace duckdb
