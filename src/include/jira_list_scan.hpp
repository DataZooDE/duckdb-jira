// Tables that are pages by startAt.
#pragma once

#include <functional>

#include "datazoo/http/request.hpp"
#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "yyjson.hpp"

#include "jira_catalog.hpp"

namespace duckdb {
namespace jira {

struct ListTable {
	//! First requests, one range each: per project, per board, or one.
	std::function<vector<Request>(ClientContext &, const Attached &, const vector<string> &only)> starts;
	std::function<Request(const Request &before, size_t start_at)> next;
	string array;  // the member that holds the rows, empty: the answer is the array
	string filter; // the column whose =, IN choose `only`: project_key, board_id
	std::function<void(duckdb_yyjson::yyjson_val *row, DataChunk &out, idx_t at)> decode;
	bool skip_refused = false; // boards without sprints
};

TableFunction ListScan(shared_ptr<const ListTable> table);

} // namespace jira
} // namespace duckdb
