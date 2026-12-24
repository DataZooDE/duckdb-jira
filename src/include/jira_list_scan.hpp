// Tables that are pages by startAt. A table is described by a ListTable; ListSpec makes it a table of the catalog, and
// the scan sees to paging, repeated and removed rows, the login, filters on one column and projection.
//
//   out.push_back(ListSpec({"versions",                                      // name
//                           {{"id", ListKind::ID, "id"}, ...},               // columns: name, kind, member
//                           [](context, attached, only) { return ...; }}));  // one ListRange per list to read
#pragma once

#include <functional>

#include "datazoo/http/request.hpp"
#include "duckdb.hpp"
#include "yyjson.hpp"

#include "jira_catalog.hpp"
#include "jira_register.hpp"

namespace duckdb {
namespace jira {

enum class ListKind {
	TEXT,
	ID,        //!< a text or a whole number, as VARCHAR
	FLAG,      //!< BOOLEAN; absent is false
	DATE,      //!< "2026-01-05"
	TIMESTAMP, //!< TIMESTAMPTZ
	USER,      //!< STRUCT(id, name)
	RANGE      //!< VARCHAR: ListRange::of, the same for all rows of one list
};

struct ListColumn {
	string name;
	ListKind kind;
	string member; //!< of the row; "location.projectKey" for a member of a member; not used by RANGE
};

//! The request for the rows from `start_at` on.
using ListPages = std::function<datazoo::http::Request(size_t start_at)>;

struct ListRange {
	ListPages pages;
	string of; //!< for a RANGE column: the project key
};

struct ListTable {
	string name;
	vector<ListColumn> columns;
	//! The lists to read, asked when the scan starts; may send requests (ReadList). `only`: the values that a filter
	//! on `filter` leaves over, as texts, to be compared exactly; empty without such a filter. (A filter that no value
	//! passes does not call this.) A value of `only` must not go into a path unchecked.
	std::function<vector<ListRange>(ClientContext &, const Attached &, const vector<string> &only)> ranges;
	string array = "values"; //!< the member that holds the rows; empty: the answer is the array
	string id = "id";        //!< the member that tells rows apart: a row that is in two lists is there once
	string filter;           //!< the column whose =, IN choose `only`
	//! True: the list has no pages, one answer holds all of it (components of a project).
	bool whole = false;
	//! False: the row is not shown (PROJECTS).
	std::function<bool(const Attached &, duckdb_yyjson::yyjson_val *row)> keep;
	//! A 400 for the first page of a list that says this: the list has no rows (boards without sprints).
	string skip_refusal;
};

TableSpec ListSpec(ListTable table);

//! A text, or a whole number as one, as an ID column shows it. Empty for anything else.
string IdText(duckdb_yyjson::yyjson_val *value);

//! Every row of one list, each once, in the order of the pages, after the login is proven; for `ranges`. `array` and
//! `id` as in ListTable. The row lives only during the call.
void ReadList(ClientContext &context, const shared_ptr<Site> &site, const ListPages &pages, const string &array, const string &id,
              const std::function<void(duckdb_yyjson::yyjson_val *row)> &each);

} // namespace jira
} // namespace duckdb
