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

// Only for the tables that are not `issues` (jira_sync_children.cpp).
//! As the catalog has them; no label can change them.
std::vector<SyncColumn> ChildColumns(const SyncCall &call);
//! One statement, into READ_ROWS. `ids`: a variable with a list of issues, none of which was read before: a change of
//! the changelog has no key per row, so it must not come twice.
void ReadChildRows(Internal &sql, const SyncCall &call, const ColumnPlan &columns, const string &ids);
//! Selects every issue with a mirrored link to one of `gone` (a SELECT of ids): the links went with them, and `updated`
//! of the other end does not tell (J-73).
string LinkedToGone(const SyncTarget &target, const string &gone);
//! Selects those of `read` (a SELECT of ids) of which the mirror has a change that READ_ROWS has not. A history only
//! grows, so there is something missing in the answer, which does not say so (J-79).
string WithMissingChanges(const SyncTarget &target, const string &read);

} // namespace jira
} // namespace duckdb
