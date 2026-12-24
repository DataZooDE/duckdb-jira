// The two shapes of a changelog (J-22): of changelog/bulkfetch (times in milliseconds, no member that is null) and of
// one issue (ISO texts, nulls). A list that is missing and a change or an issue without an id are errors, as rows
// would be missing without a word. Values are left as they are: who decodes them records what does not fit.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "jira_json.hpp"

namespace duckdb {
namespace jira {

//! One change of one issue; each of its items is a changed field.
struct Change {
	std::string issue_id, id;
	duckdb_yyjson::yyjson_val *value = nullptr; //!< for author and created
	std::vector<duckdb_yyjson::yyjson_val *> items;
};

struct ChangelogPage {
	JsonDoc doc {nullptr, duckdb_yyjson::yyjson_doc_free};
	std::vector<Change> changes;
	std::string next_token; //!< bulk: empty on the last page
	bool is_last = false;   //!< of one issue
};

//! The body of a 200 to changelog/bulkfetch. False with an error text; out is only written on success.
bool ReadBulkChangelog(const std::string &body, ChangelogPage &out, std::string &error);
//! The body of a 200 to issue/<id>/changelog, which does not name the issue. Cloud is not asked this way.
bool ReadIssueChangelog(const std::string &body, const std::string &issue_id, ChangelogPage &out, std::string &error);

//! `created` in either shape, as microseconds since 1970. False if it is no time of the years 1 to 9999.
bool ReadChangeTime(duckdb_yyjson::yyjson_val *value, int64_t &micros);

//! Follows the tokens of one changelog/bulkfetch. The pages count changes, so an issue can be on several of them;
//! whatever would make them go on for ever is an error.
class ChangelogCursor {
public:
	enum class State { MORE, DONE, FAILED };

	//! Takes the page that Token() asked for, and removes from it the changes that an earlier one had.
	State Advance(ChangelogPage &page);
	//! For the next request; empty for the first one.
	const std::string &Token() const {
		return token;
	}
	const std::string &Error() const {
		return error;
	}

private:
	State Fail(const std::string &message);

	State state = State::MORE;
	std::string token, error;
	std::unordered_set<std::string> tokens;
	std::unordered_set<std::string> changes; //!< issue/change
	size_t pages = 0, empty_pages = 0;
};

} // namespace jira
} // namespace duckdb
