#include "jira_changelog.hpp"

#include "jira_time.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

constexpr int64_t FIRST_MILLIS = -62135596800000; // 0001-01-01
constexpr int64_t LAST_MILLIS = 253402300799999;  // 9999-12-31
//! Pages without changes but with a new token could go on for ever.
constexpr size_t MOST_EMPTY_PAGES = 100;

const char *const BULK = "Jira's changelog/bulkfetch: ";
const char *const OF_ISSUE = "Jira's changelog of an issue: ";

bool Parse(const std::string &body, JsonDoc &doc) {
	// BIGNUM_AS_RAW: one huge number must not make the whole page unreadable. Without INSITU the text is not written to.
	doc.reset(yyjson_read_opts(const_cast<char *>(body.data()), body.size(), YYJSON_READ_BIGNUM_AS_RAW, nullptr,
	                           nullptr));
	return yyjson_is_obj(JsonRoot(doc));
}

//! The changes of one issue: its list of them.
bool ReadChanges(yyjson_val *list, const std::string &issue_id, std::vector<Change> &out, std::string &error) {
	size_t i, n;
	yyjson_val *value;
	yyjson_arr_foreach(list, i, n, value) {
		Change change {issue_id, JsonText(value, "id"), value, {}};
		if (change.id.empty()) {
			error = "a change of issue " + issue_id + " has no id";
			return false;
		}
		const auto items = JsonMember(value, "items");
		const auto where = "change " + change.id + " of issue " + issue_id;
		if (!yyjson_is_arr(items)) {
			error = where + " has no list of items";
			return false;
		}
		size_t j, m;
		yyjson_val *item;
		yyjson_arr_foreach(items, j, m, item) {
			if (!yyjson_is_obj(item)) {
				error = where + " has an item that is no object";
				return false;
			}
			change.items.push_back(item);
		}
		out.push_back(std::move(change));
	}
	return true;
}

bool ReadBulk(yyjson_val *root, ChangelogPage &page, std::string &error) {
	const auto issues = JsonMember(root, "issueChangeLogs");
	if (!yyjson_is_arr(issues)) {
		error = "the answer has no list 'issueChangeLogs'";
		return false;
	}
	size_t i, n;
	yyjson_val *issue;
	yyjson_arr_foreach(issues, i, n, issue) {
		const auto id = JsonText(issue, "issueId");
		const auto changes = JsonMember(issue, "changeHistories");
		if (id.empty()) {
			error = "an issue has no usable id";
			return false;
		}
		if (!yyjson_is_arr(changes)) {
			error = "issue " + id + " has no list of changes";
			return false;
		}
		if (!ReadChanges(changes, id, page.changes, error)) {
			return false;
		}
	}
	const auto token = JsonMember(root, "nextPageToken");
	if (token && !yyjson_is_null(token) && !yyjson_is_str(token)) {
		error = "the nextPageToken is not a text";
		return false;
	}
	page.next_token = JsonText(token);
	return true;
}

} // namespace

bool ReadBulkChangelog(const std::string &body, ChangelogPage &out, std::string &error) {
	ChangelogPage page;
	std::string problem;
	if (!Parse(body, page.doc)) {
		problem = "the answer is not a JSON object";
	} else if (ReadBulk(JsonRoot(page.doc), page, problem)) {
		out = std::move(page);
		error.clear();
		return true;
	}
	error = BULK + problem;
	return false;
}

bool ReadIssueChangelog(const std::string &body, const std::string &issue_id, ChangelogPage &out, std::string &error) {
	ChangelogPage page;
	if (!Parse(body, page.doc)) {
		error = std::string(OF_ISSUE) + "the answer is not a JSON object";
		return false;
	}
	const auto root = JsonRoot(page.doc);
	const auto values = JsonMember(root, "values"), is_last = JsonMember(root, "isLast");
	std::string problem;
	if (!yyjson_is_arr(values)) {
		problem = "the answer has no list 'values'";
	} else if (!yyjson_is_bool(is_last)) {
		problem = "the answer does not say whether it is the last page";
	} else if (ReadChanges(values, issue_id, page.changes, problem)) {
		page.is_last = yyjson_get_bool(is_last);
		out = std::move(page);
		error.clear();
		return true;
	}
	error = OF_ISSUE + problem;
	return false;
}

bool ReadChangeTime(yyjson_val *value, int64_t &micros) {
	if (yyjson_is_str(value)) {
		return ParseTimestamp(JsonText(value), micros);
	}
	if (!yyjson_is_int(value) || (yyjson_is_uint(value) && yyjson_get_uint(value) > uint64_t(LAST_MILLIS))) {
		return false;
	}
	const auto millis = yyjson_get_sint(value);
	if (millis < FIRST_MILLIS || millis > LAST_MILLIS) {
		return false;
	}
	micros = millis * 1000;
	return true;
}

ChangelogCursor::State ChangelogCursor::Fail(const std::string &message) {
	error = message;
	return state = State::FAILED;
}

ChangelogCursor::State ChangelogCursor::Advance(ChangelogPage &page) {
	if (state != State::MORE) {
		return state;
	}
	const auto number = std::to_string(++pages);
	const bool empty = page.changes.empty();
	std::vector<Change> fresh;
	for (auto &change : page.changes) {
		if (changes.insert(change.issue_id + "/" + change.id).second) {
			fresh.push_back(std::move(change));
		}
	}
	page.changes = std::move(fresh);
	token = page.next_token;
	if (token.empty()) {
		return state = State::DONE;
	}
	if (!tokens.insert(token).second) {
		return Fail("Jira's changelog runs in a loop: page " + number + " has a nextPageToken that was used before");
	}
	if (!empty && page.changes.empty()) {
		return Fail("Jira's changelog runs in a loop: page " + number + " has only changes that came before");
	}
	empty_pages = empty ? empty_pages + 1 : 0;
	if (empty_pages == MOST_EMPTY_PAGES) {
		return Fail("Jira's changelog does not end: " + std::to_string(MOST_EMPTY_PAGES) +
		            " pages one after another have no changes and say that more follow");
	}
	return state;
}

} // namespace jira
} // namespace duckdb
