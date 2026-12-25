// Stubs: package S6 of docs/design/sync.md.
#include "jira_sync_store.hpp"

namespace duckdb {
namespace jira {

const char *const READ_ROWS = "_jira_rows";
const char *const READ_ISSUES = "_jira_issues";
const char *const GONE_ISSUES = "_jira_gone";
const char *const READ_AGAIN = "_jira_again";

struct SyncStore::State {
	SyncTarget target;
};

SyncStore::SyncStore(ClientContext &, Internal &, SyncTarget target) : state(new State {std::move(target)}) {
}

SyncStore::~SyncStore() = default;

StoredMirror SyncStore::Claim(const string &, const std::function<void(const StoredMirror &)> &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

void SyncStore::CheckClaim() {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

RunCounts SyncStore::Apply(const ApplyPlan &, RunRecord &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

void SyncStore::Release(const RunRecord &, const string &) {
}

} // namespace jira
} // namespace duckdb
