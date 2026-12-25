#include <catch2/catch_test_macros.hpp>

#include <set>

#include "jira_answers.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;
using namespace duckdb_yyjson; // NOLINT

using Texts = std::vector<std::string>;

static const ProjectScope EVERYWHERE;
static const ProjectScope ONLY_DEV {{"10000"}, {"DEV"}};

static std::string Issue(const std::string &id, const std::string &key, const std::string &project = "10000") {
	return R"({"id":")" + id + R"(","key":")" + key + R"(","fields":{"summary":"s","project":{"id":")" + project +
	       R"("}}})";
}

static std::string Issue(const std::string &id) {
	return Issue(id, "DEV-" + id);
}

static std::string Failed(const std::string &id, const std::string &message) {
	return R"({"id":")" + id + R"(","errorMessage":")" + message + R"("})";
}

static std::string Join(const Texts &parts) {
	std::string out;
	for (auto &p : parts) {
		out += (out.empty() ? "" : ",") + p;
	}
	return out;
}

static std::string Answer(const Texts &issues, const Texts &errors = {}) {
	return R"({"expand":"names","issues":[)" + Join(issues) + R"(],"issueErrors":[)" + Join(errors) + "]}";
}

static Texts IdsOf(const FetchedPage &page) {
	Texts ids;
	for (auto issue : page.issues) {
		ids.push_back(JsonText(issue, "id"));
	}
	return ids;
}

static std::string ListError(const std::string &body) {
	ListedPage page;
	page.ids = {"untouched"};
	std::string error;
	CHECK_FALSE(ReadListedPage(body, page, error));
	CHECK(page.ids == Texts {"untouched"});
	return error;
}

static std::string FetchError(std::string body, const Texts &asked, Asked how = Asked::IDS,
                              const ProjectScope &scope = EVERYWHERE) {
	FetchedPage page;
	page.gone = 99;
	std::string error;
	CHECK_FALSE(ReadFetchedPage(std::move(body), asked, how, scope, page, error));
	CHECK(page.gone == 99);
	return error;
}

TEST_CASE("a page of a search has ids and says how it goes on", "[answers]") {
	ListedPage page;
	std::string error;
	REQUIRE(ReadListedPage(R"({"issues":[{"id":"10002"},{"id":"10001"},{"id":"10003","key":"DEV-3"}],)"
	                       R"("nextPageToken":"t1","isLast":false})",
	                       page, error));
	CHECK(page.ids == Texts {"10002", "10001", "10003"});
	CHECK(page.page.rows == 3);
	CHECK((page.page.first_id == "10002" && page.page.last_id == "10003"));
	CHECK((page.page.next_token == "t1" && page.page.has_is_last && !page.page.is_last));
	REQUIRE(page.issues.size() == 3);
	CHECK(JsonText(page.issues[2], "key") == "DEV-3");

	REQUIRE(ReadListedPage(R"({"issues":[],"isLast":true,"nextPageToken":null,"warnings":[]})", page, error));
	CHECK((page.ids.empty() && page.issues.empty() && page.page.rows == 0 && page.page.first_id.empty()));
	CHECK((page.page.next_token.empty() && page.page.is_last));
	CHECK(error.empty());
}

TEST_CASE("a page without token and isLast says so to the cursor", "[answers]") {
	ListedPage page;
	std::string error;
	for (auto body : {R"({"issues":[{"id":"1"}]})", R"({"issues":[{"id":"1"}],"isLast":null})",
	                  R"({"issues":[{"id":"1"}],"isLast":false,"nextPageToken":""})"}) {
		INFO(body);
		REQUIRE(ReadListedPage(body, page, error));
		CHECK(TokenPageCursor().Advance(page.page) == TokenPageCursor::State::FAILED);
	}
}

TEST_CASE("an id that is listed twice is left to the listing", "[answers]") {
	ListedPage page;
	std::string error;
	REQUIRE(ReadListedPage(R"({"issues":[{"id":"1"},{"id":"1"}],"isLast":true})", page, error));
	CHECK(page.ids == Texts {"1", "1"});
}

TEST_CASE("a warning of the search is an error", "[answers]") {
	const std::string start = R"({"issues":[{"id":"1"}],"isLast":true,"warnings":)";
	const std::string text = "Jira's search gave a warning, so its result may be incomplete: ";
	CHECK(ListError(start + R"(["The result was cut short.","Try less."]})") ==
	      text + "The result was cut short. Try less.");
	CHECK(ListError(start + R"("cut short"})") == text + "cut short");
	CHECK(ListError(start + R"([{"code":7}]})") == text + R"([{"code":7}])");
	CHECK(ListError(start + R"({"message":"cut"}})") == text + R"({"message":"cut"})");
	CHECK(ListError(start + "[\"\"]}") == text + R"([""])");
	CHECK(ListError(start + "true}") == text + "true");
	CHECK(ListError(start + "[\"" + std::string(5000, 'x') + "\"]}").size() < 700);
	CHECK(ListError(R"({"issues":[],"isLast":true,"warnings":[],"warnings":["x"]})") ==
	      "Jira's search: the answer has 'warnings' twice");
	ListedPage page;
	std::string error;
	for (auto none : {"null", "[]", "{}", "\"\"", "false"}) {
		INFO(none);
		CHECK(ReadListedPage(start + none + "}", page, error));
	}
}

TEST_CASE("a search answer that could hide rows is an error", "[answers]") {
	const std::string who = "Jira's search: ";
	CHECK(ListError("") == who + "the answer is empty");
	CHECK(ListError(" <html>login</html>") ==
	      who + "expected JSON, got HTML (a wrong site address, a login page or a proxy?)");
	CHECK(ListError(R"({"issues":[{"id":"1"})").find(who + "the answer is not valid JSON (") == 0);
	CHECK(ListError(R"({"issues":[],"isLast":true} x)").find(who + "the answer is not valid JSON (") == 0);
	for (auto body : {"[]", "null", "7", "{}", R"({"issues":null})", R"({"issues":{"id":"1"}})", R"({"issues":"1"})",
	                  R"({"errorMessages":["x"]})"}) {
		INFO(body);
		CHECK(ListError(body) == who + "the answer has no list 'issues'");
	}
	CHECK(ListError(R"({"issues":[{"id":"1"}],"issues":[],"isLast":true})") == who + "the answer has 'issues' twice");
	for (auto issue :
	     {"1", "null", "[]", "{}", R"({"id":1})", R"({"id":""})", R"({"id":"01"})", R"({"id":"DEV-1"})",
	      R"({"id":["1"]})", R"({"id":"1000000000000000000"})", R"({"id":"1\u0000"})", R"({"id":"1","id":"2"})"}) {
		INFO(issue);
		CHECK(ListError(std::string(R"({"issues":[{"id":"5"},)") + issue + R"(],"isLast":true})") ==
		      who + "an issue in the answer has no usable id");
	}
	CHECK(ListError(R"({"issues":[],"isLast":true,"nextPageToken":7})") == who + "'nextPageToken' is not a text");
	CHECK(ListError(R"({"issues":[],"isLast":"true"})") == who + "'isLast' is neither true nor false");
	CHECK(ListError(R"({"issues":[],"isLast":true,"isLast":false})") == who + "the answer has 'isLast' twice");
	CHECK(ListError(R"({"issues":[],"isLast":true,"nextPageToken":null,"nextPageToken":"t"})") ==
	      who + "the answer has 'nextPageToken' twice");
}

TEST_CASE("fetched issues come in the order asked for", "[answers]") {
	FetchedPage page;
	std::string error, body = Answer({Issue("1"), Issue("2"), Issue("3")});
	REQUIRE(ReadFetchedPage(std::move(body), {"3", "1", "2"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK(IdsOf(page) == Texts {"3", "1", "2"});
	CHECK((page.again.empty() && page.why.empty() && page.gone == 0 && page.outside == 0));
	CHECK(body.empty()); // NOLINT: moved from, and its memory is free
	FetchedPage moved = std::move(page);
	CHECK(IdsOf(moved) == Texts {"3", "1", "2"});
}

TEST_CASE("an issue that Jira could not deliver is not gone", "[answers]") {
	FetchedPage page;
	std::string error;
	REQUIRE(ReadFetchedPage(Answer({Issue("2")}, {Failed("4", ""), Failed("1", "Try again."), Failed("5", "Other.")}),
	                        {"1", "2", "3", "4", "5"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK(IdsOf(page) == Texts {"2"});
	CHECK(page.again == Texts {"4", "1", "5"});
	CHECK(page.why == "Try again.");
	CHECK(page.gone == 1);
	REQUIRE(
	    ReadFetchedPage(Answer({}, {R"({"id":"1","errorMessage":7})"}), {"1"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK((page.again == Texts {"1"} && page.why == "Jira gave no reason"));
	REQUIRE(ReadFetchedPage(Answer({}), {"1", "2"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK((page.issues.empty() && page.again.empty() && page.why.empty() && page.gone == 2));
}

TEST_CASE("a block of ids brings what was asked for, each once", "[answers]") {
	const std::string who = "Jira's issue/bulkfetch: ";
	CHECK(FetchError(Answer({Issue("1"), Issue("9")}), {"1", "2"}) ==
	      who + "the answer names issue 9, which was not asked for");
	CHECK(FetchError(Answer({Issue("1"), Issue("1")}), {"1", "2"}) == who + "the answer names issue 1 twice");
	CHECK(FetchError(Answer({Issue("1")}, {Failed("9", "x")}), {"1", "2"}) ==
	      who + "the answer names issue 9, which was not asked for");
	CHECK(FetchError(Answer({Issue("1")}, {Failed("1", "x")}), {"1"}) == who + "the answer names issue 1 twice");
	CHECK(FetchError(Answer({}, {Failed("1", "x"), Failed("1", "x")}), {"1"}) ==
	      who + "the answer names issue 1 twice");
	FetchedPage page;
	std::string error;
	REQUIRE(ReadFetchedPage(Answer({Issue("1")}), {"1", "2", "1", "2"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK((IdsOf(page) == Texts {"1"} && page.gone == 1));
}

TEST_CASE("a page names the ids that are missing", "[answers][unread]") {
	FetchedPage page;
	std::string error;
	// not in either list, or of another project; in the order asked for, and each once
	REQUIRE(ReadFetchedPage(Answer({Issue("1"), Issue("2", "HR-2", "10001")}, {Failed("4", "Try again.")}),
	                        {"5", "4", "3", "2", "1", "3", "4"}, Asked::IDS, ONLY_DEV, page, error));
	CHECK(page.unread == Texts {"5", "3", "2"});
	CHECK(page.again == Texts {"4"}); // it is not gone, only late
	REQUIRE(ReadFetchedPage(Answer({}), {"2", "1"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK(page.unread == Texts {"2", "1"});
	REQUIRE(ReadFetchedPage(Answer({Issue("2"), Issue("1")}), {"1", "2"}, Asked::IDS, ONLY_DEV, page, error));
	CHECK(page.unread.empty());
	REQUIRE(ReadFetchedPage(Answer({}, {Failed("1", "x")}), {"1"}, Asked::IDS, EVERYWHERE, page, error));
	CHECK(page.unread.empty());
	// OLD-1 or NEW-7 led to it: nobody can tell which one is missing
	REQUIRE(ReadFetchedPage(Answer({Issue("7", "NEW-7")}), {"OLD-1", "NEW-7"}, Asked::KEYS, EVERYWHERE, page, error));
	CHECK((page.unread.empty() && page.gone == 1));
}

TEST_CASE("a moved issue comes under its new key, and once", "[answers]") {
	FetchedPage page;
	std::string error;
	REQUIRE(ReadFetchedPage(Answer({Issue("7", "NEW-7")}), {"OLD-1"}, Asked::KEYS, EVERYWHERE, page, error));
	CHECK((IdsOf(page) == Texts {"7"} && page.gone == 0));
	REQUIRE(ReadFetchedPage(Answer({Issue("7", "NEW-7"), Issue("3", "DEV-3"), Issue("7", "NEW-7")}),
	                        {"OLD-1", "NEW-7", "dev-3", "DEV-3"}, Asked::KEYS, EVERYWHERE, page, error));
	CHECK((IdsOf(page) == Texts {"7", "3"} && page.gone == 1)); // OLD-1 or NEW-7: nobody can tell that both led to it
	REQUIRE(ReadFetchedPage(Answer({Issue("7", "NEW-7")}, {Failed("7", "x"), Failed("8", "y"), Failed("8", "z")}),
	                        {"OLD-1", "NEW-7", "DEV-8", "DEV-9"}, Asked::KEYS, EVERYWHERE, page, error));
	CHECK((IdsOf(page) == Texts {"7"} && page.again == Texts {"8"} && page.why == "y" && page.gone == 2));
	REQUIRE(ReadFetchedPage(Answer({}, {Failed("DEV-8", "y")}), {"dev-8"}, Asked::KEYS, EVERYWHERE, page, error));
	CHECK((page.again == Texts {"DEV-8"} && page.gone == 0));
	CHECK(FetchError(Answer({Issue("1"), Issue("2")}), {"DEV-1"}, Asked::KEYS) ==
	      "Jira's issue/bulkfetch: the answer names more issues than were asked for");
}

TEST_CASE("issues of other projects are dropped and counted", "[answers]") {
	FetchedPage page;
	std::string error;
	REQUIRE(ReadFetchedPage(Answer({Issue("1"), Issue("2", "HR-2", "10001")}), {"1", "2", "3"}, Asked::IDS, ONLY_DEV,
	                        page, error));
	CHECK((IdsOf(page) == Texts {"1"} && page.outside == 1 && page.gone == 1));
	const auto hr = Issue("2", "HR-2", "10001");
	REQUIRE(ReadFetchedPage(Answer({hr, hr}), {"HR-2", "HR-1"}, Asked::KEYS, ONLY_DEV, page, error));
	CHECK((page.issues.empty() && page.outside == 1 && page.gone == 1));
}

TEST_CASE("an issue whose project is not known is an error where projects matter", "[answers]") {
	for (auto fields : {"", R"(,"fields":null)", R"(,"fields":[])", R"(,"fields":{})", R"(,"fields":{"project":null})",
	                    R"(,"fields":{"project":"10000"})", R"(,"fields":{"project":{"key":"DEV"}})",
	                    R"(,"fields":{"project":{"id":10000}})", R"(,"fields":{"project":{"id":"10000","id":"10001"}})",
	                    R"(,"fields":{"project":{"id":"10000"},"project":{"id":"10001"}})",
	                    R"(,"fields":{"project":{"id":"10000"}},"fields":{"project":{"id":"10001"}})"}) {
		INFO(fields);
		const auto body = Answer({std::string(R"({"id":"1","key":"DEV-1")") + fields + "}"});
		CHECK(FetchError(body, {"1"}, Asked::IDS, ONLY_DEV) ==
		      "Jira's issue/bulkfetch: issue 1 came without its project, so PROJECTS cannot be checked");
	}
}

TEST_CASE("an issue can come without fields, but not with something else in their place", "[answers]") {
	FetchedPage page;
	std::string error;
	for (auto how : {Asked::IDS, Asked::KEYS}) {
		const std::vector<std::string> asked {how == Asked::IDS ? "1" : "DEV-1"};
		// it has none of those asked for (J-54), or not all of them (J-31)
		for (auto fields : {"", R"(,"fields":{})", R"(,"fields":{"summary":null})"}) {
			INFO(fields);
			const auto body = Answer({std::string(R"({"id":"1","key":"DEV-1")") + fields + "}"});
			CHECK(ReadFetchedPage(std::string(body), asked, how, EVERYWHERE, page, error));
			CHECK(IdsOf(page) == Texts {"1"});
		}
		for (auto fields :
		     {R"(,"fields":null)", R"(,"fields":[])", R"(,"fields":"x")", R"(,"fields":{},"fields":{})"}) {
			INFO(fields);
			const auto body = Answer({std::string(R"({"id":"1","key":"DEV-1")") + fields + "}"});
			CHECK_FALSE(ReadFetchedPage(std::string(body), asked, how, EVERYWHERE, page, error));
			CHECK(error == "Jira's issue/bulkfetch: issue 1 came with fields that cannot be read");
		}
	}
}

TEST_CASE("a bulkfetch answer that could hide rows is an error", "[answers]") {
	const std::string who = "Jira's issue/bulkfetch: ";
	CHECK(FetchError("", {"1"}) == who + "the answer is empty");
	CHECK(FetchError("<html>", {"1"}).find(who + "expected JSON, got HTML") == 0);
	CHECK(FetchError(R"(["Too many issues"])", {"1"}) == who + "the answer has no list 'issues'");
	CHECK(FetchError(R"({"issueErrors":[]})", {"1"}) == who + "the answer has no list 'issues'");
	// Without the second list nobody can tell an issue that is gone from one that could not be delivered.
	CHECK(FetchError(R"({"issues":[]})", {"1"}) == who + "the answer has no list 'issueErrors'");
	CHECK(FetchError(R"({"issues":[],"issueErrors":null})", {"1"}) == who + "the answer has no list 'issueErrors'");
	CHECK(FetchError(R"({"issues":[],"issueErrors":{"1":"x"}})", {"1"}) ==
	      who + "the answer has no list 'issueErrors'");
	CHECK(FetchError(R"({"issues":[],"issues":[],"issueErrors":[]})", {"1"}) == who + "the answer has 'issues' twice");
	CHECK(FetchError(R"({"issues":[],"issueErrors":[],"issueErrors":[]})", {"1"}) ==
	      who + "the answer has 'issueErrors' twice");
	for (auto issue : {"1", "null", "{}", R"({"id":1,"key":"DEV-1"})", R"({"id":"x","key":"DEV-1"})",
	                   R"({"id":"1","id":"1","key":"DEV-1"})"}) {
		INFO(issue);
		CHECK(FetchError(Answer({issue}), {"1"}) == who + "an issue in the answer has no usable id");
		CHECK(FetchError(Answer({}, {issue}), {"1"}) == who + "an entry of 'issueErrors' has no usable id");
	}
	for (auto issue : {R"({"id":"1"})", R"({"id":"1","key":""})", R"({"id":"1","key":1})",
	                   R"({"id":"1","key":"DEV-1","key":"DEV-2"})"}) {
		INFO(issue);
		CHECK(FetchError(Answer({issue}), {"1"}) == who + "issue 1 came without a usable key");
	}
	CHECK(FetchError(Answer({}, {Failed("DEV-1", "x")}), {"1"}) == who + "an entry of 'issueErrors' has no usable id");
	CHECK(FetchError(Answer({}, {Failed("a b", "x")}), {"DEV-1"}, Asked::KEYS) ==
	      who + "an entry of 'issueErrors' has no usable id");
}

TEST_CASE("deep, huge and odd values inside an issue do no harm", "[answers]") {
	const std::string deep(200000, '['), end(200000, ']');
	const auto with = [](const std::string &value) {
		return Answer({R"({"id":"1","key":"DEV-1","fields":{"x":)" + value + R"(,"project":{"id":"10000"}}})"});
	};
	FetchedPage page;
	std::string error;
	for (auto &value : {deep + end, "\"" + std::string(5000000, 'x') + "\"", std::string("1e999"),
	                    std::string(5000, '9'), std::string("-1e-999"), std::string(R"("\u0000")")}) {
		INFO(value.substr(0, 20));
		REQUIRE(ReadFetchedPage(with(value), {"1"}, Asked::IDS, ONLY_DEV, page, error));
		CHECK(IdsOf(page) == Texts {"1"});
	}
	CHECK(FetchError(with(deep), {"1"}).find("the answer is not valid JSON (") != std::string::npos);
	CHECK(ListError(deep).find("the answer is not valid JSON (") != std::string::npos);
	CHECK(ListError(R"({"issues":)" + deep + end + R"(,"isLast":true})").find("no usable id") != std::string::npos);
	CHECK(ListError(R"({"issues":[],"isLast":true,"warnings":)" + deep + end + "}").size() < 700);
}

TEST_CASE("each asked id ends in one place, in any order", "[answers][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int round = 0; round < FuzzRounds(300); round++) {
		std::set<std::string> distinct;
		for (int i = rng.Int(1, 60); i > 0; i--) {
			distinct.insert(std::to_string(rng.Int(1, 200)));
		}
		Texts asked(distinct.begin(), distinct.end()), issues, errors, brought, unread;
		std::shuffle(asked.begin(), asked.end(), rng.gen);
		std::set<std::string> again;
		size_t gone = 0, outside = 0;
		for (auto &id : asked) {
			switch (rng.Int(0, 3)) {
			case 0:
				issues.push_back(Issue(id));
				brought.push_back(id);
				break;
			case 1:
				issues.push_back(Issue(id, "HR-" + id, "10001"));
				unread.push_back(id);
				outside++;
				break;
			case 2:
				errors.push_back(Failed(id, "x"));
				again.insert(id);
				break;
			default:
				unread.push_back(id);
				gone++;
			}
		}
		std::shuffle(issues.begin(), issues.end(), rng.gen);
		std::shuffle(errors.begin(), errors.end(), rng.gen);
		const auto body = Answer(issues, errors);
		FetchedPage page;
		std::string error;
		REQUIRE(ReadFetchedPage(std::string(body), asked, Asked::IDS, ONLY_DEV, page, error));
		REQUIRE(IdsOf(page) == brought);
		REQUIRE(page.again.size() == again.size());
		REQUIRE(std::set<std::string>(page.again.begin(), page.again.end()) == again);
		REQUIRE((page.gone == gone && page.outside == outside));
		REQUIRE(page.unread == unread);

		// Cut off anywhere, it is an error and never a shorter answer.
		const auto cut = body.substr(0, static_cast<size_t>(rng.Int(0, static_cast<int>(body.size()) - 1)));
		REQUIRE_FALSE(ReadFetchedPage(std::string(cut), asked, Asked::IDS, ONLY_DEV, page, error));
		REQUIRE_FALSE(error.empty());
	}
}

TEST_CASE("whatever arrives is read as a whole or is an error", "[answers][property]") {
	const Texts pieces {"{",
	                    "}",
	                    "[",
	                    "]",
	                    ",",
	                    ":",
	                    "\"issues\":",
	                    "\"issueErrors\":",
	                    "\"id\":",
	                    "\"1\"",
	                    "\"2\"",
	                    "1",
	                    "null",
	                    "\"key\":",
	                    "\"DEV-1\"",
	                    "\"fields\":",
	                    "\"isLast\":",
	                    "true",
	                    "false",
	                    "\"\xFF\"",
	                    "\"nextPageToken\":",
	                    "\"warnings\":",
	                    "\"project\":",
	                    R"({"id":"1"})",
	                    R"({"id":"2","key":"DEV-2","fields":{"project":{"id":"10000"}}})",
	                    R"("issues":[)",
	                    R"(],"issueErrors":[],)",
	                    R"("isLast":true)"};
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int round = 0; round < FuzzRounds(20000); round++) {
		const auto body = "{" + rng.Text(pieces, 14) + "}";
		INFO(body);
		ListedPage listed;
		std::string error;
		if (ReadListedPage(body, listed, error)) {
			REQUIRE((listed.ids.size() == listed.page.rows && listed.issues.size() == listed.page.rows));
		} else {
			REQUIRE_FALSE(error.empty());
		}
		for (auto how : {Asked::IDS, Asked::KEYS}) {
			FetchedPage page;
			error.clear();
			if (ReadFetchedPage(std::string(body), {"1", "2", "3"}, how, ONLY_DEV, page, error)) {
				REQUIRE(page.issues.size() + page.again.size() + page.gone + page.outside == 3);
			} else {
				REQUIRE_FALSE(error.empty());
			}
		}
	}
}

TEST_CASE("two documents are compared, but not at any depth", "[json]") {
	CHECK(SameJson(R"({"a":[1,"]"],"b":"\\"})", R"({ "b": "\\", "a": [1, "]"] })"));
	CHECK_FALSE(SameJson(R"({"a":1})", R"({"a":2})"));
	CHECK_FALSE(SameJson("", ""));
	CHECK_FALSE(SameJson("{", "{"));
	const auto nested = [](size_t depth) {
		return std::string(depth, '[') + std::string(depth, ']');
	};
	CHECK(SameJson(nested(500), nested(500)));
	CHECK_FALSE(SameJson(nested(501), nested(501)));
	CHECK_FALSE(SameJson(nested(5000000), nested(5000000)));
	// brackets in a text are no levels
	const auto text = "\"" + std::string(1000, '[') + "\\\"" + std::string(1000, '{') + "\"";
	CHECK(SameJson(text, text));
}
