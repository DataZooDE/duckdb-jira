// Follows nextPageToken through a search. Every way in which pages could end early or repeat is an error, because the
// rows of a scan must be complete.
#pragma once

#include <string>
#include <unordered_set>

namespace duckdb {
namespace jira {

//! What a page of /search/jql says about itself.
struct TokenPage {
	std::string next_token; //!< empty: the answer has none
	bool has_is_last = false;
	bool is_last = false;
	size_t rows = 0;
	std::string first_id; //!< of its first and last issue
	std::string last_id;
};

class TokenPageCursor {
public:
	enum class State { MORE, DONE, FAILED };

	//! Takes the page that Token() asked for.
	State Advance(const TokenPage &page);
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
	std::string token;
	std::string error;
	std::unordered_set<std::string> seen;
	TokenPage previous;
	size_t pages = 0;
};

} // namespace jira
} // namespace duckdb
