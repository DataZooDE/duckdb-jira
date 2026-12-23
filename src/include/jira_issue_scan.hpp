// The scan of the issues table, also behind jira_query.
#pragma once

#include <chrono>

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/logical_operator.hpp"

#include "jira_answers.hpp"
#include "jira_catalog.hpp"
#include "jira_filter.hpp"
#include "jira_jql.hpp"
#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

//! COUNT: only count(*) is asked for, so the ids of the search are enough.
enum class Way { BY_ID, SEARCH, COUNT, LIST_AND_FETCH };

//! A part of the WHERE clause; all of them hold for each row.
struct IssueFilter {
	Pred pred;
	string sql; // for EXPLAIN
};

//! What Jira is asked of the WHERE clause. True for a moment only, as names and values come and go on the site.
struct SentFilters {
	bool nothing = false;       // no row can match: no request
	vector<string> ids_or_keys; // these issues, without a search
	Asked asked = Asked::IDS;
	vector<string> conditions; // complete JQL terms; PROJECTS is added by the scan
	vector<string> unsent;     // SQL of what DuckDB checks alone
	std::chrono::steady_clock::time_point at;
};

struct IssueScanBind : public TableFunctionData {
	Attached attached;
	optional_ptr<TableCatalogEntry> table; // of an attached site: DuckDB takes virtual columns and rowid from it
	shared_ptr<const Metadata> metadata;
	JqlParts jql;            // the user's, in jira_query
	bool keep_order = false; // jira_query with ORDER BY
	vector<IssueFilter> filters;
	SentFilters sent;                        // as planned, for EXPLAIN and a scan that starts at once
	idx_t limit = DConstants::INVALID_INDEX; // a hint
	bool filtered = false;                   // DuckDB may drop rows of the scan before it counts them for LIMIT
	bool counts = false;                     // a hint: no column is read
};

unique_ptr<IssueScanBind> BindIssues(ClientContext &context, const Attached &attached);
TableFunction IssueScan();
//! After DuckDB's optimizer: LIMIT above a scan, and count(*).
void SetScanHints(LogicalOperator &plan);

} // namespace jira
} // namespace duckdb
