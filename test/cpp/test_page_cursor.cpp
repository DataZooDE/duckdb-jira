#include <catch2/catch_test_macros.hpp>
#include "jira_page_cursor.hpp"

using namespace duckdb::jira;
using State = TokenPageCursor::State;

static TokenPage Page(const std::string &next, bool is_last, const std::string &first, const std::string &last) {
	TokenPage p;
	p.next_token = next;
	p.has_is_last = true;
	p.is_last = is_last;
	p.rows = first.empty() ? 0 : 2;
	p.first_id = first;
	p.last_id = last;
	return p;
}

TEST_CASE("tokens are followed until the last page", "[paging]") {
	TokenPageCursor c;
	CHECK(c.Token().empty());
	CHECK(c.Advance(Page("t1", false, "1", "2")) == State::MORE);
	CHECK(c.Token() == "t1");
	CHECK(c.Advance(Page("t2", false, "3", "4")) == State::MORE);
	CHECK(c.Advance(Page("", true, "5", "6")) == State::DONE);
	CHECK(c.Error().empty());
}

TEST_CASE("an empty page in the middle does not end the search", "[paging]") {
	TokenPageCursor c;
	CHECK(c.Advance(Page("t1", false, "", "")) == State::MORE);
	CHECK(c.Advance(Page("t2", false, "", "")) == State::MORE);
	CHECK(c.Advance(Page("", true, "1", "2")) == State::DONE);
}

TEST_CASE("only isLast = true ends a search", "[paging]") {
	TokenPageCursor c;
	auto page = Page("t1", false, "1", "2");
	page.has_is_last = false; // a token says enough
	CHECK(c.Advance(page) == State::MORE);
	page = Page("", false, "3", "4");
	page.has_is_last = false;
	CHECK(c.Advance(page) == State::FAILED);
	CHECK(c.Error() ==
	      "Jira's search ended early: page 2 has no nextPageToken and does not say that it is the last one "
	      "(isLast is missing); the result would be incomplete");
	TokenPageCursor empty; // an answer that says nothing at all is not an empty result
	CHECK(empty.Advance(TokenPage()) == State::FAILED);
}

TEST_CASE("a token on a page that calls itself the last is followed", "[paging]") {
	TokenPageCursor c; // contradictory: one request too many is better than lost rows
	CHECK(c.Advance(Page("t1", true, "1", "2")) == State::MORE);
	CHECK(c.Advance(Page("", true, "3", "4")) == State::DONE);
}

TEST_CASE("an end without isLast is an error", "[paging]") {
	TokenPageCursor c;
	CHECK(c.Advance(Page("t1", false, "1", "2")) == State::MORE);
	CHECK(c.Advance(Page("", false, "3", "4")) == State::FAILED);
	CHECK(c.Error() == "Jira's search ended early: page 2 says that more follow (isLast is false) but has no "
	                   "nextPageToken; the result would be incomplete");
}

TEST_CASE("a loop is an error, whether a token or a page repeats", "[paging]") {
	TokenPageCursor direct;
	CHECK(direct.Advance(Page("t1", false, "1", "2")) == State::MORE);
	CHECK(direct.Advance(Page("t1", false, "3", "4")) == State::FAILED);
	CHECK(direct.Error() == "Jira's search runs in a loop: page 2 has a nextPageToken that was used before");
	TokenPageCursor wide;
	CHECK(wide.Advance(Page("t1", false, "1", "2")) == State::MORE);
	CHECK(wide.Advance(Page("t2", false, "3", "4")) == State::MORE);
	CHECK(wide.Advance(Page("t1", false, "5", "6")) == State::FAILED);
	TokenPageCursor same_rows;
	CHECK(same_rows.Advance(Page("t1", false, "1", "2")) == State::MORE);
	CHECK(same_rows.Advance(Page("t2", false, "1", "2")) == State::FAILED);
	CHECK(same_rows.Error() == "Jira's search runs in a loop: page 2 has the same issues as the page before");
}

TEST_CASE("a finished cursor stays finished", "[paging]") {
	TokenPageCursor c;
	CHECK(c.Advance(Page("", false, "1", "2")) == State::FAILED);
	CHECK(c.Advance(Page("t1", false, "3", "4")) == State::FAILED);
	TokenPageCursor done;
	CHECK(done.Advance(Page("", true, "1", "2")) == State::DONE);
	CHECK(done.Advance(Page("t1", false, "3", "4")) == State::DONE);
}
