// The scan of the issues table, also behind jira_query.
#pragma once

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"

#include "jira_answers.hpp"
#include "jira_catalog.hpp"
#include "jira_jql.hpp"
#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

enum class Way { BY_ID, SEARCH, LIST_AND_FETCH };

struct IssueScanBind : public TableFunctionData {
	Attached attached;
	optional_ptr<TableCatalogEntry> table; // of an attached site: DuckDB takes virtual columns and rowid from it
	shared_ptr<const Metadata> metadata;
	Way way = Way::LIST_AND_FETCH;
	JqlParts jql;               // the user's, in jira_query
	vector<string> conditions;  // Translation::jql of what is sent; PROJECTS is added by the scan
	vector<string> ids_or_keys; // BY_ID
	Asked asked = Asked::IDS;
	bool nothing = false;                    // no row can match: no request
	bool keep_order = false;                 // jira_query with ORDER BY
	idx_t limit = DConstants::INVALID_INDEX; // a hint
};

unique_ptr<IssueScanBind> BindIssues(ClientContext &context, const Attached &attached);
TableFunction IssueScan();

} // namespace jira
} // namespace duckdb
