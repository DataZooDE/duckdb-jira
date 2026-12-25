// The scan of the issues table, also behind jira_query; and which issues the tables read that come out of issues.
#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include "datazoo/http_duckdb/paged_scan.hpp"
#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/logical_operator.hpp"

#include "jira_answers.hpp"
#include "jira_catalog.hpp"
#include "jira_filter.hpp"
#include "jira_issue_fetch.hpp"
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
	//! Ids that this login changed lately, newest first: a search can still miss them. Filled when a scan starts.
	vector<string> recent;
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

	//! The user's JQL says which issues and in which order, and DuckDB cannot check that.
	bool HasOwnJql() const {
		return !jql.where.empty() || keep_order;
	}
};

unique_ptr<IssueScanBind> BindIssues(ClientContext &context, const Attached &attached);
TableFunction IssueScan();
//! After DuckDB's optimizer: LIMIT above a scan, and count(*).
void SetScanHints(LogicalOperator &plan);

// ---- for comments, worklogs and changelog: an IssueScanBind as a member of their own bind data says which issues they
// read. As a member, because LIMIT and count(*) are about other rows than issues.

bool PushdownIsOn(ClientContext &context); //!< jira_pushdown
//! All filters stay with DuckDB, which also removes what Jira finds by an old key or in another case. They can come in
//! more than one call, and DuckDB 1.5 hands over the same ones again: they need no second decision. `read`: what a
//! filter says about the issue, OTHER for nothing.
void ChooseIssues(ClientContext &context, IssueScanBind &bind, const vector<unique_ptr<Expression>> &filters,
                  const std::function<Pred(const Expression &filter)> &read);
//! What is sent by a statement that starts now; it can have been planned long ago.
SentFilters SentNow(ClientContext &context, Site &site, const IssueScanBind &bind);
//! What EXPLAIN shows of the JQL.
string DescribeJql(const IssueScanBind &bind);

//! The ids of Site::Recent(), newest first. A key among them is looked up, which costs a request.
vector<string> ChangedLately(ClientContext &context, Site &site);
//! Of those, the ones that a search takes to show as they are now (J-17).
std::vector<std::string> ToReconcile(const vector<string> &recent);
//! `listed`: the ids are those of a search, else named by a filter or changed lately: then some may be no issue.
using MakeBlock =
    std::function<std::unique_ptr<datazoo::http::PageSource>(std::vector<std::string> ids_or_keys, bool listed)>;
//! For scan.unread, before anything is read: null if nobody listens (jira_unread.hpp).
shared_ptr<UnreadScan> BeginUnread(ClientContext &context, const SentFilters &sent);
//! The issues that `sent` names, or else those that a search lists, in blocks of scan.rule. To a search of the
//! extension's own the recent ones are added, as DuckDB checks all filters again; the user's JQL reconciles them.
void ReadBlocks(PagedScanOptions &options, const Fetching &scan, const IssueScanBind &bind, const SentFilters &sent,
                const MakeBlock &make);
//! What a scan reads is known from its bind data alone, and DuckDB copies plans, and on 1.5 compares them, by writing
//! them: this tells it not to. A precaution, as in ServiceNow's scan: no wrong result has been seen here without it.
void RefuseCopies(TableFunction &function);

} // namespace jira
} // namespace duckdb
