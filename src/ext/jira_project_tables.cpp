// The tables projects and users.
#include "jira_list_scan.hpp"

#include "jira_json.hpp"

namespace duckdb {
namespace jira {

namespace {

//! All that the user sees, or those of PROJECTS.
ListTable Projects() {
	ListTable table;
	table.name = "projects";
	table.columns = {{"id", ListKind::ID, "id"},           {"key", ListKind::TEXT, "key"},
	                 {"name", ListKind::TEXT, "name"},     {"type", ListKind::TEXT, "projectTypeKey"},
	                 {"style", ListKind::TEXT, "style"},   {"lead", ListKind::USER, "lead"},
	                 {"archived", ListKind::FLAG, "archived"}};
	table.ranges = [](ClientContext &, const Attached &attached, const vector<string> &) {
		const auto site = attached.site;
		// Jira lists only live projects unless asked for the others too (J-59).
		return vector<ListRange> {{[site](size_t start_at) {
			                           auto request = site->Api().List(SiteList::PROJECTS, start_at);
			                           request.target += "&status=live&status=archived";
			                           return request;
		                           },
		                           string()}};
	};
	table.keep = [](const Attached &attached, duckdb_yyjson::yyjson_val *row) {
		return attached.options.projects.Allows(JsonText(row, "id"));
	};
	return table;
}

//! Everybody who can browse users sees all of them, whatever PROJECTS says.
ListTable Users() {
	ListTable table;
	table.name = "users";
	table.columns = {{"id", ListKind::ID, "accountId"},      {"name", ListKind::TEXT, "displayName"},
	                 {"email", ListKind::TEXT, "emailAddress"}, {"active", ListKind::FLAG, "active"},
	                 {"type", ListKind::TEXT, "accountType"},   {"time_zone", ListKind::TEXT, "timeZone"}};
	table.array = "";
	table.id = "accountId";
	table.ranges = [](ClientContext &, const Attached &attached, const vector<string> &) {
		const auto site = attached.site;
		return vector<ListRange> {
		    {[site](size_t start_at) { return site->Api().List(SiteList::USERS, start_at); }, string()}};
	};
	return table;
}

} // namespace

void AddProjectTables(vector<TableSpec> &out) {
	out.push_back(ListSpec(Projects()));
	out.push_back(ListSpec(Users()));
}

} // namespace jira
} // namespace duckdb
