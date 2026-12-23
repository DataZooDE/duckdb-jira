#include "jira_page_cursor.hpp"

namespace duckdb {
namespace jira {

TokenPageCursor::State TokenPageCursor::Fail(const std::string &message) {
	error = message;
	return state = State::FAILED;
}

TokenPageCursor::State TokenPageCursor::Advance(const TokenPage &page) {
	if (state != State::MORE) {
		return state;
	}
	const auto number = std::to_string(++pages);
	if (pages > 1 && page.rows > 0 && page.rows == previous.rows && page.first_id == previous.first_id &&
	    page.last_id == previous.last_id) {
		return Fail("Jira's search runs in a loop: page " + number + " has the same issues as the page before");
	}
	if (page.next_token.empty()) {
		if (!page.has_is_last) {
			return Fail("Jira's search ended early: page " + number +
			            " has no nextPageToken and does not say that it is the last one (isLast is missing); the "
			            "result would be incomplete");
		}
		if (!page.is_last) {
			return Fail("Jira's search ended early: page " + number +
			            " says that more follow (isLast is false) but has no nextPageToken; the result would be "
			            "incomplete");
		}
		token.clear();
		return state = State::DONE;
	}
	if (!seen.insert(page.next_token).second) {
		return Fail("Jira's search runs in a loop: page " + number + " has a nextPageToken that was used before");
	}
	token = page.next_token;
	previous = page;
	return state;
}

} // namespace jira
} // namespace duckdb
