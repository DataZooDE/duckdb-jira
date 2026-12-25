// What a call of jira_sync says, checked without DuckDB and without a request (docs/design/sync.md).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace jira {

//! The tables that can be mirrored: those whose rows belong to issues.
enum class SyncTable { ISSUES, COMMENTS, WORKLOGS, CHANGELOG, LINKS };

const char *NameOf(SyncTable table);

struct SyncTarget {
	std::string db, schema, table;

	//! lake.main.issues, for texts.
	std::string Text() const;
	//! main.issues in lower case, for the state, which lies in the same database: that can be attached under another
	//! name next time.
	std::string Key() const;
};

//! The options as they were given. Spans are in microseconds, a month being 30 days.
struct SyncOptions {
	SyncOptions();

	std::string table, target, query, deletes;
	bool some_fields;                //!< `fields` was given
	std::vector<std::string> fields; //!< empty items stand for NULL
	int64_t overlap, reconcile_every, refresh_every;
	bool reconcile_scheduled, refresh_scheduled; //!< false: NULL, never
	bool full, limited;                          //!< limited: max_delete was given
	int64_t max_delete;
	bool accept_empty;
	std::vector<std::string> accept_missing_projects; //!< keys
};

// Both throw std::invalid_argument with a text for the user, without the name of the function.

//! `target`: database.schema.table, database.table or table.
SyncTarget ReadTarget(const SyncOptions &options, const std::string &default_db);

//! Every mistake that can be seen without asking anybody. `catalog` and `target` are for the line that is given to
//! copy.
SyncTable CheckOptions(const SyncOptions &options, const std::string &catalog, const SyncTarget &target);

} // namespace jira
} // namespace duckdb
