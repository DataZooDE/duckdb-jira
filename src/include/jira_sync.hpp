// One run of jira_sync, behind the table function.
#pragma once

#include "jira_catalog.hpp"
#include "jira_sync_store.hpp"

namespace duckdb {
namespace jira {

struct SyncCall {
	Attached attached;
	SyncOptions options;
	SyncTable table = SyncTable::ISSUES;
	SyncTarget target;
};

struct SyncResult {
	RunRecord record;
	int64_t watermark = NO_TIME;
	int64_t conversion_failures = 0;
};

//! Commits on its own, or throws and leaves the target as it was.
SyncResult RunSync(ClientContext &context, const SyncCall &call);

//! Fills READ_ROWS for these issues of a table that is not `issues` (package S8).
void ReadChildRows(Internal &sql, const SyncCall &call, const std::vector<std::string> &issue_ids);
//! Every issue that has a mirrored link to one of these, which are gone: the links went with them, and `updated` of the
//! other end does not tell (J-73).
std::vector<std::string> LinkedToGone(Internal &sql, const SyncTarget &target, const std::vector<std::string> &gone);

} // namespace jira
} // namespace duckdb
