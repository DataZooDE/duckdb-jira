// What a mirror of comments, worklogs, changelog or links needs besides a run for issues (jira_sync_run.cpp).
#include "jira_sync.hpp"

#include "jira_register.hpp"

namespace duckdb {
namespace jira {

std::vector<SyncColumn> ChildColumns(const SyncCall &call) {
	std::vector<SyncColumn> columns;
	for (auto &table : FixedTables()) {
		if (table.name != NameOf(call.table)) {
			continue;
		}
		for (idx_t i = 0; i < table.columns.size(); i++) {
			const auto type = table.TypeOf(i, call.attached.options.rich_text);
			columns.push_back({table.columns[i], "", type.ToString(), false});
		}
	}
	return columns;
}

void ReadChildRows(Internal &sql, const SyncCall &call, const ColumnPlan &columns, const string &ids) {
	string into, from;
	for (auto &column : columns.columns) {
		into += (into.empty() ? "" : ", ") + Quote(column.name);
	}
	for (auto &name : columns.read) {
		from += (from.empty() ? "s." : ", s.") + Quote(name);
	}
	sql.Run("INSERT INTO " + string(READ_ROWS) + " (" + into + ") SELECT " + from + " FROM " +
	        Quote(call.attached.name) + ".main." + NameOf(call.table) + " AS s WHERE s.issue_id IN getvariable('" +
	        ids + "')");
}

string LinkedToGone(const SyncTarget &target, const string &gone) {
	const auto links = Quote(target.db) + "." + Quote(target.schema) + "." + Quote(target.table);
	return "SELECT DISTINCT issue_id FROM " + links + " WHERE linked_issue_id IN (" + gone +
	       ") AND issue_id IS NOT NULL";
}

string WithMissingChanges(const SyncTarget &target, const string &read) {
	const auto history = Quote(target.db) + "." + Quote(target.schema) + "." + Quote(target.table);
	return "SELECT DISTINCT issue_id FROM (SELECT DISTINCT issue_id, id FROM " + history + " WHERE issue_id IN (" +
	       read + ")) t WHERE NOT EXISTS (FROM " + READ_ROWS + " r WHERE r.issue_id = t.issue_id AND r.id = t.id)";
}

} // namespace jira
} // namespace duckdb
