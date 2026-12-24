#include <catch2/catch_test_macros.hpp>

#include "jira_changelog.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;
using namespace duckdb_yyjson; // NOLINT

namespace {

const char *const BULK = R"({"issueChangeLogs": [
  {"issueId": "10002", "changeHistories": [
    {"id": "31", "author": {"accountId": "a", "displayName": "Ann"}, "created": 1767598212345, "items": [
      {"field": "status", "fieldId": "status", "from": "1", "fromString": "To Do", "to": "3", "toString": "Done"},
      {"field": "resolution", "fieldId": "resolution", "to": "10000", "toString": "Done"}]},
    {"id": "30", "created": 1767598212345, "items": [{"field": "summary", "fromString": "", "toString": "x"}]}]},
  {"issueId": "10001", "changeHistories": [{"id": "7", "created": 1767598212000, "items": []}]}],
  "nextPageToken": "abc"})";

ChangelogPage Bulk(const std::string &body) {
	ChangelogPage page;
	std::string error;
	REQUIRE(ReadBulkChangelog(body, page, error));
	return page;
}

std::string Refused(const std::string &body) {
	ChangelogPage page;
	page.next_token = "untouched";
	std::string error;
	REQUIRE_FALSE(ReadBulkChangelog(body, page, error));
	CHECK(page.next_token == "untouched");
	return error;
}

std::string Member(yyjson_val *object, const char *name) {
	const auto value = JsonMember(object, name);
	return !value ? "absent" : yyjson_is_null(value) ? "null" : "'" + JsonText(value) + "'";
}

//! One page with these changes, each "issue/id".
ChangelogPage Page(const std::vector<std::string> &changes, const std::string &token) {
	ChangelogPage page;
	for (auto &name : changes) {
		Change change;
		change.issue_id = name.substr(0, name.find('/'));
		change.id = name.substr(name.find('/') + 1);
		page.changes.push_back(change);
	}
	page.next_token = token;
	return page;
}

} // namespace

TEST_CASE("the bulk shape: every change of every issue, in the order it came", "[changelog]") {
	auto page = Bulk(BULK);
	REQUIRE(page.changes.size() == 3);
	CHECK(page.next_token == "abc");
	auto &first = page.changes[0];
	CHECK((first.issue_id == "10002" && first.id == "31"));
	REQUIRE(first.items.size() == 2);
	CHECK(Member(first.items[0], "fromString") == "'To Do'");
	CHECK(Member(first.items[1], "from") == "absent");
	int64_t micros = 0;
	CHECK(ReadChangeTime(JsonMember(first.value, "created"), micros));
	CHECK(micros == 1767598212345000);
	// the same millisecond: both are there
	CHECK(page.changes[1].id == "30");
	CHECK(Member(page.changes[1].items[0], "fromString") == "''");
	CHECK(JsonMember(page.changes[1].value, "author") == nullptr);
	CHECK((page.changes[2].issue_id == "10001" && page.changes[2].items.empty()));
}

TEST_CASE("the shape of one issue: ISO texts and nulls", "[changelog]") {
	ChangelogPage page;
	std::string error;
	REQUIRE(ReadIssueChangelog(R"({"startAt": 0, "maxResults": 100, "total": 1, "isLast": true, "values": [
	    {"id": "31", "author": null, "created": "2026-01-05T08:30:12.345+0100", "items": [
	      {"field": "resolution", "fieldId": "resolution", "from": null, "fromString": null, "to": "1",
	       "toString": "Done"}]}]})",
	                           "10002", page, error));
	REQUIRE(page.changes.size() == 1);
	CHECK(page.is_last);
	CHECK((page.changes[0].issue_id == "10002" && page.changes[0].id == "31"));
	CHECK(Member(page.changes[0].items[0], "from") == "null");
	int64_t micros = 0;
	CHECK(ReadChangeTime(JsonMember(page.changes[0].value, "created"), micros));
	CHECK(micros == 1767598212345000);
	CHECK_FALSE(ReadIssueChangelog(R"({"values": []})", "1", page, error));
	CHECK(error == "Jira's changelog of an issue: the answer does not say whether it is the last page");
	CHECK_FALSE(ReadIssueChangelog(R"({"isLast": true})", "1", page, error));
}

TEST_CASE("a broken answer is an error, not fewer rows", "[changelog]") {
	const std::string who = "Jira's changelog/bulkfetch: ";
	CHECK(Refused("") == who + "the answer is not a JSON object");
	CHECK(Refused("[]") == who + "the answer is not a JSON object");
	CHECK(Refused("{\"issueChangeLogs\": [") == who + "the answer is not a JSON object");
	CHECK(Refused("{}") == who + "the answer has no list 'issueChangeLogs'");
	CHECK(Refused(R"({"issueChangeLogs": {}})") == who + "the answer has no list 'issueChangeLogs'");
	CHECK(Refused(R"({"issueChangeLogs": [{"changeHistories": []}]})") == who + "an issue has no usable id");
	CHECK(Refused(R"({"issueChangeLogs": [{"issueId": 10001, "changeHistories": []}]})") ==
	      who + "an issue has no usable id");
	CHECK(Refused(R"({"issueChangeLogs": [{"issueId": "1"}]})") == who + "issue 1 has no list of changes");
	CHECK(Refused(R"({"issueChangeLogs": [{"issueId": "1", "changeHistories": [{"items": []}]}]})") ==
	      who + "a change of issue 1 has no id");
	CHECK(Refused(R"({"issueChangeLogs": [{"issueId": "1", "changeHistories": [{"id": 5, "items": []}]}]})") ==
	      who + "a change of issue 1 has no id");
	CHECK(Refused(R"({"issueChangeLogs": [{"issueId": "1", "changeHistories": [{"id": "5"}]}]})") ==
	      who + "change 5 of issue 1 has no list of items");
	CHECK(Refused(R"({"issueChangeLogs": [{"issueId": "1", "changeHistories": [{"id": "5", "items": [1]}]}]})") ==
	      who + "change 5 of issue 1 has an item that is no object");
	CHECK(Refused(R"({"issueChangeLogs": [], "nextPageToken": 7})") == who + "the nextPageToken is not a text");
	CHECK(Bulk(R"({"issueChangeLogs": [], "nextPageToken": null})").next_token.empty());
}

TEST_CASE("a time that is none", "[changelog]") {
	for (std::string text : {"null", "true", "\"soon\"", "\"2026-01-05T08:30:12\"", "1.5", "{}", "1e400",
	                         "99999999999999999999999999", "253402300800000", "-62135596800001",
	                         "9223372036854775807", "18446744073709551615"}) {
		INFO(text);
		const auto page =
		    Bulk(R"({"issueChangeLogs": [{"issueId": "1", "changeHistories": [{"id": "5", "items": [], "created": )" +
		         text + "}]}]}");
		int64_t micros = 7;
		CHECK_FALSE(ReadChangeTime(JsonMember(page.changes[0].value, "created"), micros));
		CHECK(micros == 7);
	}
	int64_t micros;
	CHECK_FALSE(ReadChangeTime(nullptr, micros));
}

TEST_CASE("the pages of an issue's history are followed, and no change is there twice", "[changelog]") {
	ChangelogCursor cursor;
	auto one = Page({"1/3", "1/2"}, "a");
	CHECK(cursor.Advance(one) == ChangelogCursor::State::MORE);
	CHECK(cursor.Token() == "a");
	auto two = Page({"1/2", "1/1", "2/2"}, ""); // one more change in between has moved 1/2 to this page
	CHECK(cursor.Advance(two) == ChangelogCursor::State::DONE);
	REQUIRE(two.changes.size() == 2);
	CHECK((two.changes[0].id == "1" && two.changes[1].issue_id == "2"));
	CHECK(cursor.Token().empty());
}

TEST_CASE("pages that would not end are an error", "[changelog]") {
	SECTION("a token again") {
		ChangelogCursor cursor;
		auto one = Page({"1/1"}, "a"), two = Page({"1/2"}, "b"), three = Page({"1/3"}, "a");
		cursor.Advance(one);
		cursor.Advance(two);
		CHECK(cursor.Advance(three) == ChangelogCursor::State::FAILED);
		CHECK(cursor.Error() == "Jira's changelog runs in a loop: page 3 has a nextPageToken that was used before");
	}
	SECTION("the same changes again") {
		ChangelogCursor cursor;
		auto one = Page({"1/1"}, "a"), two = Page({"1/1"}, "b");
		cursor.Advance(one);
		CHECK(cursor.Advance(two) == ChangelogCursor::State::FAILED);
		CHECK(cursor.Error() == "Jira's changelog runs in a loop: page 2 has only changes that came before");
	}
	SECTION("empty pages without end") {
		ChangelogCursor cursor;
		for (int i = 0; i < 99; i++) {
			auto page = Page({}, std::to_string(i));
			REQUIRE(cursor.Advance(page) == ChangelogCursor::State::MORE);
		}
		auto page = Page({}, "last");
		CHECK(cursor.Advance(page) == ChangelogCursor::State::FAILED);
		CHECK(cursor.Error() == "Jira's changelog does not end: 100 pages one after another have no changes and say "
		                        "that more follow");
	}
}

TEST_CASE("any bytes are read or refused, never more", "[changelog][property]") {
	Rng rng;
	const std::string body = BULK;
	for (int round = 0; round < FuzzRounds(2000); round++) {
		std::string text = body;
		for (int n = rng.Int(1, 4); n > 0 && !text.empty(); n--) {
			const auto at = static_cast<size_t>(rng.Int(0, static_cast<int>(text.size()) - 1));
			switch (rng.Int(0, 3)) {
			case 0:
				text.erase(at, static_cast<size_t>(rng.Int(1, 20)));
				break;
			case 1:
				text.insert(at, rng.Text({"[", "]", "{", "}", "\"", ",", ":", "1e999", "null"}, 3));
				break;
			case 2:
				text[at] = static_cast<char>(rng.Int(0, 255));
				break;
			default:
				text.resize(at + 1);
			}
		}
		INFO(FuzzSeed() << ": " << text);
		ChangelogPage page;
		std::string error;
		const bool read = ReadBulkChangelog(text, page, error);
		CHECK(read == error.empty());
		int64_t micros;
		for (auto &change : page.changes) {
			ReadChangeTime(JsonMember(change.value, "created"), micros);
		}
		ReadIssueChangelog(text, "1", page, error);
	}
}
