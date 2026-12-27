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
#include "jira_names.hpp"

namespace duckdb {

class LogicalDelete;
class LogicalGet;
class LogicalInsert;
class LogicalProjection;
class LogicalUpdate;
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
	idx_t deletes = 0; //!< of `staged`
	idx_t rows = 0;    //!< that became `staged`: an UPDATE of a status can make several changes of one
};

//! Of the values of one transaction.
constexpr idx_t MAX_STAGED_BYTES = idx_t(256) << 20;
//! What a file needs at most besides its bytes.
constexpr idx_t BESIDE_CONTENT = 4096;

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
	const shared_ptr<Site> &Login(ClientContext &context);
	//! How many more changes jira_max_write_rows allows: for rows that cost a request each.
	idx_t Room(ClientContext &context) const;
	//! How many bytes more the transaction can hold: for values that are large enough to look before they are copied.
	idx_t BytesLeft(ClientContext &context) const;
	//! False: jira_max_write_rows or jira_max_delete_rows is reached. The row is only counted, for the error of
	//! CheckLimits, so it need not be made. All rows of a statement have the same `op`.
	bool TakesMore(ClientContext &context, ChangeOp op = ChangeOp::INSERT);
	//! A value as it is sent. Looks up the names of users. Throws "<statement> issues.<column>: ..." for a mistake.
	SentField Encode(ClientContext &context, const char *statement, const FieldColumn &column, WrittenValue value);
	//! Sets neither seq nor statement: Finish does. Throws if the transaction holds too much.
	void Add(ClientContext &context, StagedChange change);
	//! At least so many changes come of each row; for the error, as rows beyond the limit are only counted.
	void SetChangesPerRow(idx_t count) {
		per_row = count;
	}
	//! The issues to which an earlier statement of this transaction gives a status.
	std::set<string> Moved(ClientContext &context) const;
	//! What was added, in the order in which it will be sent: for what is only known after the last row.
	std::vector<StagedChange> &Added() {
		return changes;
	}
	//! Throws if the transaction would send more than the settings allow. Finish does it too.
	void CheckLimits(ClientContext &context) const;
	//! After the last row, also if there was none. Throws if a limit is exceeded; then nothing is staged.
	void Finish(ClientContext &context);

private:
	JiraTransaction &In(ClientContext &context) const;

	Catalog &catalog;
	const WriteTarget &target;
	shared_ptr<Site> site;
	std::vector<StagedChange> changes;
	UserNames users;
	idx_t per_row = 1;
	idx_t rows = 0;    //!< that were added
	idx_t refused = 0; //!< rows beyond the limit
	idx_t deletes = 0; //!< also those that were refused
	idx_t bytes = 0;
};

//! A value of SQL as jira_encode.hpp takes it. `value` has the type of the column.
WrittenValue ToWritten(const FieldColumn &column, const Value &value);

//! Throws for everything that is wrong before a row is read.
PhysicalOperator &PlanIssueInsert(PhysicalPlanGenerator &planner, LogicalInsert &op,
                                  optional_ptr<PhysicalOperator> source, WriteTarget target);
PhysicalOperator &PlanIssueUpdate(PhysicalPlanGenerator &planner, LogicalUpdate &op, PhysicalOperator &source,
                                  WriteTarget target);
PhysicalOperator &PlanIssueDelete(PhysicalPlanGenerator &planner, LogicalDelete &op, PhysicalOperator &source,
                                  WriteTarget target);
//! While DuckDB binds an UPDATE: its scan brings the rich text that is overwritten too, as the statement saw it.
void BindOldTexts(LogicalGet &get, LogicalProjection &projection, LogicalUpdate &update, const Metadata &metadata);
//! The same for a DELETE that is bound: `updated`, as the statement saw it.
void BindOldUpdated(LogicalDelete &remove, const Metadata &metadata);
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
