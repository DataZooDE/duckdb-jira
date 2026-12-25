// The target of jira_sync and its state, _jira.sync_state, sync_runs and sync_issues in the same database. Asks Jira
// nothing.
#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>

#include "duckdb.hpp"

#include "jira_internal.hpp"
#include "jira_sync_plan.hpp"

namespace duckdb {
namespace jira {

// Temporary tables of the internal connection. Stage creates them, whoever reads fills them, Apply takes them over.
//! The columns of the target that are not gone, under their names in the mirror: every row of the issues in
//! READ_ISSUES. A key that is there twice counts once, the newest of an issue; but a change of the changelog has no key
//! per row, so its rows must be there once. The run may add columns of its own to it: Apply names those that it takes.
extern const char *const READ_ROWS;
extern const char *const READ_ISSUES; //!< issue_id, project_id, updated: the issues whose rows were read and came
extern const char *const GONE_ISSUES; //!< issue_id, deleted BOOLEAN: to be removed; false for those that left the query
//! issue_id: what the mirror has of them stays, and the next run reads them again. One that is also in READ_ISSUES gets
//! its rows and is read again all the same. One that was never read has no project_id in sync_issues.
extern const char *const READ_AGAIN;

struct StoredMirror {
	bool exists = false; //!< false: no run has committed yet, and nothing below is set
	int32_t generation = 1;
	Binding binding;
	MirrorState state = {NO_TIME, NO_TIME, NO_TIME, 0};
	std::map<string, string> project_keys; //!< by id, as ApplyPlan::project_keys of the last run
	int64_t rows_now = -1;                 //!< of the target; -1 if it is not there
};

struct RunCounts {
	//! Rows of the target. `restored`: new ones, not in `inserted`, of issues without a change of their own.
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
	//! Where the window of changes began: a new row of an issue whose `updated` is older counts as restored.
	int64_t changed_since = NO_TIME;
};

class SyncStore {
public:
	//! `renew_every` is for tests. `sql` must outlive the store.
	SyncStore(ClientContext &caller, Internal &sql, SyncTarget target,
	          std::chrono::milliseconds renew_every = std::chrono::hours(1));
	~SyncStore();

	//! Claims the target in a transaction of its own, and creates the state tables if they are missing. Throws if
	//! another run has it, if a table is there that is no mirror, or if `accept` throws, which sees the state; nothing
	//! is changed then. It must not ask Jira: the transaction is open, and it may be called again.
	StoredMirror Claim(const string &run_id, const std::function<void(const StoredMirror &)> &accept);
	//! From the claim on a thread renews it once an hour, on a connection of its own. Throws if another run has taken
	//! it over; a statement of `sql` that runs at that moment is interrupted, so ask here after an InterruptException.
	void CheckClaim();
	//! Creates the four temporary tables, empty.
	void Stage(const ColumnPlan &columns);
	//! One transaction: target, sync_issues, state and the row in sync_runs. Only if the claim is still held. Repeated
	//! if another mirror in the same DuckLake got in its way.
	RunCounts Apply(const ApplyPlan &plan, RunRecord &record);
	//! After any error: gives the claim back if it is still held and writes the failed run down. Does nothing if Claim
	//! refused the run. Never throws.
	void Release(const RunRecord &record, const string &error);

private:
	//! Defined in jira_sync_store.cpp.
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
