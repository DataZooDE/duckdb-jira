// The tables boards and sprints. Jira has no list of sprints: every board shows its own and can show those of others.
#include "jira_list_scan.hpp"

#include "jira_json.hpp"

#include <algorithm>
#include <set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

//! The list of all boards, or with PROJECTS one for each project.
vector<ListRange> BoardLists(const Attached &attached) {
	const auto site = attached.site;
	auto ids = attached.options.projects.ids;
	if (ids.empty()) {
		ids.emplace_back();
	}
	vector<ListRange> lists;
	for (auto &id : ids) {
		lists.push_back({[site, id](size_t start_at) {
			                 auto request = site->Api().List(SiteList::BOARDS, start_at);
			                 if (!id.empty()) {
				                 request.target += "&projectKeyOrId=" + id;
			                 }
			                 return request;
		                 },
		                 string()});
	}
	return lists;
}

//! A board of a project can be located in another one; with PROJECTS only those inside are shown.
bool InScope(const Attached &attached, yyjson_val *board) {
	return attached.options.projects.Allows(IdText(JsonMember(JsonMember(board, "location"), "projectId")));
}

ListTable Boards() {
	ListTable table;
	table.name = "boards";
	table.columns = {{"id", ListKind::ID, "id"},
	                 {"name", ListKind::TEXT, "name"},
	                 {"type", ListKind::TEXT, "type"},
	                 {"project_key", ListKind::TEXT, "location.projectKey"}};
	table.ranges = [](ClientContext &, const Attached &attached, const vector<string> &) {
		return BoardLists(attached);
	};
	table.keep = InScope;
	return table;
}

//! board_id is the board that a sprint was made on. That board shows it, so a filter on board_id needs only the boards
//! it names. But a board that is not in the list (deleted, hidden, outside PROJECTS) can be named by sprints that
//! others show: then all boards are asked.
ListTable Sprints() {
	ListTable table;
	table.name = "sprints";
	table.columns = {{"id", ListKind::ID, "id"},
	                 {"board_id", ListKind::ID, "originBoardId"},
	                 {"name", ListKind::TEXT, "name"},
	                 {"state", ListKind::TEXT, "state"},
	                 {"goal", ListKind::TEXT, "goal"},
	                 {"start_date", ListKind::TIMESTAMP, "startDate"},
	                 {"end_date", ListKind::TIMESTAMP, "endDate"},
	                 {"complete_date", ListKind::TIMESTAMP, "completeDate"}};
	table.filter = "board_id";
	table.skip_refusal = "The board does not support sprints";
	table.ranges = [](ClientContext &context, const Attached &attached, const vector<string> &only) {
		const auto site = attached.site;
		std::set<string> boards;
		for (auto &list : BoardLists(attached)) {
			ReadList(context, site, list.pages, "values", "id", [&](yyjson_val *board) {
				if (InScope(attached, board)) {
					boards.insert(IdText(JsonMember(board, "id")));
				}
			});
		}
		const auto listed = [&](const string &id) {
			return boards.count(id) > 0;
		};
		if (!only.empty() && std::all_of(only.begin(), only.end(), listed)) {
			boards = std::set<string>(only.begin(), only.end());
		}
		vector<ListRange> ranges;
		for (auto &id : boards) {
			ranges.push_back({[site, id](size_t start_at) { return site->Api().Sprints(id, start_at); }, string()});
		}
		return ranges;
	};
	return table;
}

} // namespace

void AddBoardTables(vector<TableSpec> &out) {
	out.push_back(ListSpec(Boards()));
	out.push_back(ListSpec(Sprints()));
}

} // namespace jira
} // namespace duckdb
