// The target of jira_sync and its state, _jira.sync_state, sync_runs and sync_issues in the same database. Asks Jira
// nothing.
#pragma once

#include <memory>

#include "duckdb.hpp"

#include "jira_internal.hpp"
#include "jira_sync_plan.hpp"

namespace duckdb {
namespace jira {

// Temporary tables of the internal connection. Whoever reads fills them; Apply takes them over.
extern const char *const READ_ROWS;   //!< the columns of the target: every row of the issues in READ_ISSUES
extern const char *const READ_ISSUES; //!< issue_id, project_id, updated: the issues whose rows were read and came
extern const char *const GONE_ISSUES; //!< issue_id, deleted BOOLEAN: to be removed; false for those that left the query
extern const char *const READ_AGAIN;  //!< issue_id: they stay as they are, and the next run reads them again

struct StoredMirror {
	bool exists = false; //!< false: the first run
	int32_t generation = 1;
	Binding binding;
	MirrorState state;
};

struct RunCounts {
	int64_t inserted = 0, updated = 0, unchanged = 0, left_query = 0, deleted = 0, restored = 0;
};

struct RunRecord {
	string run_id, mode, deletes_by, note;
	int64_t rows_read = 0;
	RunCounts counts;
};

//! What a run has decided.
struct ApplyPlan {
	RunKind kind;
	Binding binding;
	ColumnPlan columns;
	MirrorState state;                     //!< of the next run; rows is counted by Apply
	std::map<string, string> project_keys; //!< by id, for the texts of later runs
};

class SyncStore {
public:
	SyncStore(ClientContext &caller, Internal &sql, SyncTarget target);
	~SyncStore();

	//! Claims the target in a transaction of its own, and creates the state tables if they are missing. Throws if
	//! another run has it, if a table is there that is no mirror, or if `accept` throws, which sees the state; nothing
	//! is changed then.
	StoredMirror Claim(const string &run_id, const std::function<void(const StoredMirror &)> &accept);
	//! From the claim on a thread renews it once an hour, on a connection of its own. Throws if another run has taken
	//! it over; a statement of `sql` that runs at that moment is interrupted.
	void CheckClaim();
	//! One transaction: target, sync_issues, state and the row in sync_runs. Only if the claim is still held. Repeated
	//! if another mirror in the same DuckLake got in its way.
	RunCounts Apply(const ApplyPlan &plan, RunRecord &record);
	//! After an error: gives the claim back if it is still held and writes the failed run down. Never throws.
	void Release(const RunRecord &record, const string &error);

private:
	//! Defined in jira_sync_store.cpp.
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
