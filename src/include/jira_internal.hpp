// SQL for a function that is built from other functions: on a connection of its own, stopped with the caller's query.
#pragma once

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"

namespace duckdb {
namespace jira {

string Quote(const string &identifier);
string Literal(const string &text);

//! Has the caller's settings that a scan of Jira reads, but jira_pushdown is on: what is asked for by id must not turn
//! into a search, which can be behind.
class Internal {
public:
	using Rows = std::vector<std::vector<Value>>;

	explicit Internal(ClientContext &caller);

	//! Throws the error of the statement. It is interrupted with the caller, by Ctrl-C and by max_execution_time.
	Rows Run(const string &sql);
	//! For COMMIT and for what cleans up: runs to its end whatever happens to the caller.
	Rows RunToTheEnd(const string &sql);
	//! The first value, NULL if there is no row.
	Value One(const string &sql);

	//! Both look into that database only: duckdb_tables() would list Jira's catalogs too.
	bool TableExists(const string &db, const string &schema, const string &table);
	vector<std::pair<string, string>> TableColumns(const string &db, const string &schema, const string &table);

	ClientContext &Context();

private:
	ClientContext &caller;
	Connection connection;
};

} // namespace jira
} // namespace duckdb
