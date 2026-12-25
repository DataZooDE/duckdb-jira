// INSERT, UPDATE and DELETE on a Jira catalog: planned, staged in the transaction, and sent at COMMIT.
#pragma once

#include "duckdb.hpp"
#include "duckdb/transaction/transaction.hpp"

#include "jira_catalog.hpp"
#include "jira_change.hpp"
#include "jira_flush.hpp"

namespace duckdb {
namespace jira {

//! What the statements of one transaction have staged. The sinks append in Finalize, so a statement that fails leaves
//! nothing.
class JiraTransaction : public Transaction {
public:
	JiraTransaction(TransactionManager &manager, ClientContext &context);

	mutex lock;
	bool wrote = false;    //!< a statement ran, also if it changed nothing: jira_last_commit() is replaced
	shared_ptr<Site> site; //!< of the first statement; another login in the same transaction is an error
	FlushOptions options;
	std::vector<StagedChange> staged;
	idx_t statements = 0;
	idx_t staged_bytes = 0;
};

//! What the last COMMIT of this connection did; copied when jira_last_commit() runs.
struct CommitLog {
	string site, commit_id;
	std::vector<StagedChange> changes;
};

//! Sends what was staged, writes the log on every path, and returns what COMMIT says; empty if it succeeds. Throws
//! nothing.
string FlushStaged(ClientContext &context, JiraTransaction &transaction);

} // namespace jira
} // namespace duckdb
