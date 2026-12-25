// The table statuses: the one list of the site's statuses, and the keys of the projects that some of them belong to.
#include "jira_list_scan.hpp"

#include "jira_json.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

//! A status that belongs to one team-managed project names it in scope.project.id. Every other one has no scope:
//! company-managed projects share it, and team-managed projects can use it too.
constexpr const char *PROJECT = "scope.project.id";

ListTable Statuses() {
	ListTable table;
	table.name = "statuses";
	table.columns = {{"id", ListKind::ID, "id"},
	                 {"name", ListKind::TEXT, "name"},
	                 {"category", ListKind::CATEGORY, "statusCategory.key"},
	                 {"description", ListKind::TEXT, "description"},
	                 {"project_id", ListKind::ID, PROJECT},
	                 {"project_key", ListKind::LOOKUP, PROJECT}};
	table.array = "";
	table.whole = true;
	table.ranges = [](ClientContext &, const Attached &attached, const vector<string> &) {
		const auto site = attached.site;
		return vector<ListRange> {
		    {[site](size_t start_at) { return site->Api().List(SiteList::STATUSES, start_at); }, string()}};
	};
	// With PROJECTS: theirs and all shared ones. Jira does not say here who uses a shared one.
	table.keep = [](const Attached &attached, yyjson_val *row) {
		const auto project = MemberAt(row, PROJECT);
		return !project || yyjson_is_null(project) || attached.options.projects.Allows(IdText(project));
	};
	table.lookup = [](ClientContext &context, const Attached &attached) {
		std::map<string, string> keys;
		ReadList(context, attached.site, EveryProject(attached.site), "values", "id", [&](yyjson_val *row) {
			const auto key = JsonText(row, "key");
			if (!key.empty()) {
				keys[JsonText(row, "id")] = key;
			}
		});
		return keys;
	};
	return table;
}

} // namespace

void AddStatusTable(vector<TableSpec> &out) {
	out.push_back(ListSpec(Statuses()));
}

} // namespace jira
} // namespace duckdb
