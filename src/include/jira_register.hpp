// What the extension registers when it loads; jira_extension.cpp calls each of these once. A package fills the
// functions of its own files.
#pragma once

#include <algorithm>
#include <functional>

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"

#include "jira_catalog.hpp"

namespace duckdb {

class ExtensionLoader;
class TableCatalogEntry;

namespace jira {

//! What the scan of such a table is bound to.
struct FixedTableBind : public TableFunctionData {
	optional_ptr<TableCatalogEntry> entry; //!< set by the catalog, for DuckDB
};

//! A fixed table of the catalog besides issues. `bind` makes a FixedTableBind.
struct TableSpec {
	string name;
	vector<string> columns;
	vector<LogicalType> types;
	std::function<unique_ptr<FunctionData>(ClientContext &, const Attached &)> bind;
	std::function<TableFunction()> function;
	vector<string> rich_text; //!< columns that are JSON documents with RICH_TEXT 'adf'
	string comment;           //!< of the table; empty: none

	LogicalType TypeOf(idx_t column, RichText wanted) const {
		const bool document =
		    wanted == RichText::ADF && std::count(rich_text.begin(), rich_text.end(), columns[column]);
		return document ? LogicalType::JSON() : types[column];
	}
};

void AddProjectTables(vector<TableSpec> &out);  // 3A projects, users
void AddReleaseTables(vector<TableSpec> &out);  // 3B versions, components
void AddBoardTables(vector<TableSpec> &out);    // 3C boards, sprints
void AddCommentTables(vector<TableSpec> &out);  // 4A comments, worklogs, attachments
void AddChangelogTable(vector<TableSpec> &out); // 4B
void AddStatusTable(vector<TableSpec> &out);    // jira_status_table.cpp
void AddLinkTable(vector<TableSpec> &out);      // jira_link_table.cpp
void AddUploadTable(vector<TableSpec> &out);    // jira_upload_table.cpp
//! All of the above, collected once (jira_extension.cpp).
const vector<TableSpec> &FixedTables();
//! What a scan of uploads is bound to.
struct UploadBind : public FixedTableBind {
	bool is_empty = false; //!< for a statement that reads every table: no rows instead of an error
};
//! Throws, as uploads has nothing to read.
[[noreturn]] void RefuseReading(const TableCatalogEntry &table);

void RegisterSettings(ExtensionLoader &loader);
void RegisterSecrets(ExtensionLoader &loader);            // 1C, jira_secret.cpp
void RegisterCatalog(ExtensionLoader &loader);            // 1D
void RegisterPing(ExtensionLoader &loader);               // 1C
void RegisterDescribe(ExtensionLoader &loader);           // 1D: also jira_refresh_metadata
void RegisterConversionFailures(ExtensionLoader &loader); // 1B, jira_decode.cpp
void RegisterRequest(ExtensionLoader &loader);            // 1F
void RegisterTextFunctions(ExtensionLoader &loader);      // 1F
void RegisterQuery(ExtensionLoader &loader);              // 2E: also jira_approximate_count
void RegisterSync(ExtensionLoader &loader);               // jira_sync.cpp
void RegisterOptimizer(ExtensionLoader &loader);          // 2B
void RegisterLastCommit(ExtensionLoader &loader);         // jira_last_commit.cpp
void RegisterLogin(ExtensionLoader &loader);              // 5B, jira_login.cpp

} // namespace jira
} // namespace duckdb
