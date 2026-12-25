// INSERT, UPDATE and DELETE on a Jira catalog: planned, staged in the transaction, and sent at COMMIT.
#pragma once

#include "duckdb.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

#include "jira_catalog.hpp"
#include "jira_change.hpp"
#include "jira_encode.hpp"
#include "jira_flush.hpp"
#include "jira_metadata.hpp"

namespace duckdb {

class LogicalInsert;
class PhysicalOperator;
class PhysicalPlanGenerator;

namespace jira {

//! What the statements of one transaction have staged. The sinks append in Finalize, so a statement that fails leaves
//! nothing.
class JiraTransaction : public Transaction {
public:
	JiraTransaction(TransactionManager &manager, ClientContext &context);

	mutex lock;
	bool wrote = false;    //!< a statement ran, also if it changed nothing: jira_last_commit() is replaced
	shared_ptr<Site> site; //!< of the first statement; another login in the same transaction is an error
	FlushOptions options;  //!< what comes from the ATTACH; the settings are read at COMMIT
	std::vector<StagedChange> staged;
	idx_t statements = 0;
	idx_t staged_bytes = 0;
};

//! What a statement writes to, as it was when it was planned.
struct WriteTarget {
	Attached attached;
	shared_ptr<const Metadata> metadata; //!< the columns of issues
};

//! What one statement has staged so far, for the sinks: rows go in with Add, and into the transaction all at once with
//! Finish. For one thread.
class Staging {
public:
	Staging(Catalog &catalog, const WriteTarget &target);

	//! The login as the secret holds it now. Throws if the transaction has staged with another one.
	Site &Login(ClientContext &context);
	//! False: jira_max_write_rows is reached. The row is only counted, for the error of Finish, so it need not be made.
	bool TakesMore(ClientContext &context);
	//! Sets neither seq nor statement: Finish does. Throws if the transaction holds too much.
	void Add(ClientContext &context, StagedChange change);
	//! After the last row, also if there was none. Throws if a limit is exceeded; then nothing is staged.
	void Finish(ClientContext &context);

private:
	JiraTransaction &In(ClientContext &context) const;

	Catalog &catalog;
	const WriteTarget &target;
	shared_ptr<Site> site;
	std::vector<StagedChange> changes;
	idx_t refused = 0; //!< rows beyond the limit
	idx_t bytes = 0;
};

//! A value of SQL as jira_encode.hpp takes it. `value` has the type of the column.
WrittenValue ToWritten(const FieldColumn &column, const Value &value);

//! Throws for everything that is wrong before a row is read.
PhysicalOperator &PlanIssueInsert(PhysicalPlanGenerator &planner, LogicalInsert &op,
                                  optional_ptr<PhysicalOperator> source, WriteTarget target);
//! MERGE, and what DuckDB makes one of (ON CONFLICT on 2.0).
[[noreturn]] void RefuseMerge();

//! Sends at COMMIT what was staged. ROLLBACK forgets it.
unique_ptr<TransactionManager> MakeTransactionManager(AttachedDatabase &db);

//! What the last COMMIT of this connection did; copied when jira_last_commit() runs.
struct CommitLog {
	string site, commit_id;
	std::vector<StagedChange> changes; //!< without their values
};
void RememberCommit(ClientContext &context, CommitLog log);

//! Sends what was staged, writes the log on every path, and returns what COMMIT says; empty if it succeeds. Throws only
//! if there is no memory for the log.
string FlushStaged(ClientContext &context, JiraTransaction &transaction);

} // namespace jira
} // namespace duckdb
