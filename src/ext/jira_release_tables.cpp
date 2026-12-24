// The tables versions and components: one list for each project.
#include "jira_list_scan.hpp"

#include "jira_json.hpp"

#include <algorithm>

namespace duckdb {
namespace jira {

namespace {

using ProjectList = std::function<datazoo::http::Request(const shared_ptr<Site> &, const string &id, size_t start_at)>;

//! One range for each project of PROJECTS that the user sees, or of those only the ones with a key in `only`. The keys
//! are read now, as a project can be renamed. The list holds live projects alone: Jira hides what is in an archived
//! one.
vector<ListRange> OfProjects(ClientContext &context, const Attached &attached, const vector<string> &only,
                             const ProjectList &list) {
	const auto site = attached.site;
	vector<ListRange> ranges;
	ReadList(
	    context, site, [site](size_t start_at) { return site->Api().List(SiteList::PROJECTS, start_at); }, "values",
	    "id",
	    [&](duckdb_yyjson::yyjson_val *row) {
		    const auto id = JsonText(row, "id"), key = JsonText(row, "key");
		    uint64_t number;
		    if (key.empty() || !ParseIssueId(id, number)) { // the id goes into a path
			    throw IOException("Jira answered GET /rest/api/3/project/search with a project without a key or an id");
		    }
		    if (attached.options.projects.Allows(id) &&
			    (only.empty() || std::find(only.begin(), only.end(), key) != only.end())) {
			    ranges.push_back({[site, id, list](size_t start_at) { return list(site, id, start_at); }, key});
		    }
	    });
	return ranges;
}

ListTable Versions() {
	ListTable table;
	table.name = "versions";
	table.columns = {{"id", ListKind::ID, "id"},
	                 {"project_key", ListKind::RANGE, ""},
	                 {"name", ListKind::TEXT, "name"},
	                 {"description", ListKind::TEXT, "description"},
	                 {"released", ListKind::FLAG, "released"},
	                 {"archived", ListKind::FLAG, "archived"},
	                 {"start_date", ListKind::DATE, "startDate"},
	                 {"release_date", ListKind::DATE, "releaseDate"}};
	table.filter = "project_key";
	table.ranges = [](ClientContext &context, const Attached &attached, const vector<string> &only) {
		return OfProjects(context, attached, only, [](const shared_ptr<Site> &site, const string &id, size_t start_at) {
			return site->Api().OfProject(id, true, start_at);
		});
	};
	return table;
}

//! The list without pages: one request, and nothing can move between pages.
ListTable Components() {
	ListTable table;
	table.name = "components";
	table.columns = {{"id", ListKind::ID, "id"},
	                 {"project_key", ListKind::RANGE, ""},
	                 {"name", ListKind::TEXT, "name"},
	                 {"description", ListKind::TEXT, "description"},
	                 {"lead", ListKind::USER, "lead"}};
	table.array = "";
	table.whole = true;
	table.filter = "project_key";
	table.ranges = [](ClientContext &context, const Attached &attached, const vector<string> &only) {
		return OfProjects(context, attached, only, [](const shared_ptr<Site> &site, const string &id, size_t) {
			return site->Api().Raw("GET", "/rest/api/3/project/" + id + "/components", "");
		});
	};
	return table;
}

} // namespace

void AddReleaseTables(vector<TableSpec> &out) {
	out.push_back(ListSpec(Versions()));
	out.push_back(ListSpec(Components()));
}

} // namespace jira
} // namespace duckdb
