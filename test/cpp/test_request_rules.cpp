#include <catch2/catch_test_macros.hpp>
#include "jira_request_rules.hpp"
#include "random_input.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>

using namespace duckdb::jira;

namespace {

const std::vector<Access> ACCESSES {Access::READ_ONLY, Access::WRITABLE, Access::ALLOW_DELETE};
const std::string V = "/rest/api/3/";

//! Which of the three catalogs may send it, as "read", "write", "delete" or "never".
std::string Needs(const std::string &method, const std::string &path) {
	const bool read = MaySend(Access::READ_ONLY, method, path);
	const bool write = MaySend(Access::WRITABLE, method, path);
	const bool destroy = MaySend(Access::ALLOW_DELETE, method, path);
	// a catalog that may do more may send all that a smaller one may
	REQUIRE((!read || write));
	REQUIRE((!write || destroy));
	return read ? "read" : write ? "write" : destroy ? "delete" : "never";
}

//! The path of the description with invented values for its placeholders.
std::string Filled(const std::string &path, const std::string &issue, const std::string &other) {
	std::string out;
	for (size_t pos = 0; pos < path.size();) {
		if (path[pos] != '{') {
			out += path[pos++];
			continue;
		}
		const auto end = path.find('}', pos);
		out += path.substr(pos, end - pos + 1) == "{issueIdOrKey}" ? issue : other;
		pos = end + 1;
	}
	return out;
}

struct Operation {
	std::string method, path, needs;
};

std::vector<Operation> Operations() {
	const std::string here = __FILE__;
	std::ifstream file(here.substr(0, here.find_last_of("/\\")) + "/../data/jira_operations.txt");
	std::vector<Operation> out;
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty() || line[0] == '#') {
			continue;
		}
		std::istringstream words(line);
		Operation op;
		words >> op.method >> op.path >> op.needs;
		out.push_back(op);
	}
	return out;
}

} // namespace

TEST_CASE("every POST and PUT of the API description against each kind of catalog", "[request]") {
	const auto operations = Operations();
	REQUIRE(operations.size() == 262);
	std::map<std::string, int> count;
	for (auto &op : operations) {
		count[op.needs]++;
		for (auto &issue : {"SUP-7", "10001"}) {
			const auto path = Filled(op.path, issue, "10001");
			INFO(op.method << " " << path);
			CHECK(PathMistake(path) == "");
			CHECK(Needs(op.method, path) == op.needs);
		}
	}
	CHECK(count["read"] == 13);
	CHECK(count["write"] == 20);
}

TEST_CASE("the writes of the Agile API, and what else it has", "[request]") {
	const std::string agile = "/rest/agile/1.0/";
	for (auto path : {"sprint", "sprint/7/issue", "backlog/issue"}) {
		INFO(path);
		CHECK(Needs("POST", agile + path) == "write");
	}
	CHECK(Needs("POST", agile + "sprint/7") == "write");
	CHECK(Needs("PUT", agile + "sprint/7") == "write");
	CHECK(Needs("GET", agile + "board/3/sprint") == "read");
	CHECK(Needs("DELETE", agile + "sprint/7") == "delete");
	for (auto path : {"sprint/7/swap", "sprint/swap/issue", "issue/rank", "board", "epic/SUP-7/issue"}) {
		INFO(path);
		CHECK(Needs("POST", agile + path) == "delete");
		CHECK(Needs("PUT", agile + path) == "delete");
	}
}

TEST_CASE("a placeholder is one id or key, never another endpoint", "[request]") {
	for (auto word : {"archive", "unarchive", "properties", "bulk", "picker", "SUP", "SUP-", "007", "1.0", "-1"}) {
		INFO(word);
		CHECK(Needs("PUT", V + "issue/" + word) == "delete");
		CHECK(Needs("POST", V + "issue/" + word + "/comment") == "delete");
	}
	CHECK(Needs("PUT", V + "issue/sup-7") == "write");
	CHECK(Needs("PUT", V + "version/SUP-7") == "delete");
	CHECK(Needs("PUT", V + "component/all") == "delete");
	CHECK(Needs("PUT", V + "issue/SUP-7/comment/all") == "delete");
	// bulk move of worklogs stands where the id of a worklog stands for PUT
	CHECK(Needs("POST", V + "issue/SUP-7/worklog/move") == "delete");
	CHECK(Needs("PUT", V + "issue/SUP-7/worklog/move") == "delete");
}

TEST_CASE("a path is on a list only as it is written there", "[request]") {
	for (auto path : {"issue/", "Issue", "issue ", "issu", "issue/bulk/", "project", "search", "jql", "search/jql/x"}) {
		INFO(path);
		CHECK_FALSE(MaySend(Access::WRITABLE, "POST", V + path));
		CHECK_FALSE(MaySend(Access::READ_ONLY, "POST", V + path));
	}
	// other versions of the API, and apps of others
	CHECK(Needs("POST", "/rest/api/2/search/jql") == "delete");
	CHECK(Needs("POST", "/rest/api/latest/issue") == "delete");
	CHECK(Needs("POST", "/rest/someapp/1.0/search/jql") == "delete");
	CHECK(Needs("GET", "/rest/someapp/1.0/report") == "read");
}

TEST_CASE("other methods are not sent", "[request]") {
	for (auto method : {"", "PATCH", "HEAD", "OPTIONS", "TRACE", "get", "Post", "GET ", "DELETE\r\n"}) {
		INFO(method);
		CHECK(Needs(method, V + "issue/SUP-7") == "never");
	}
	CHECK(Needs("GET", V + "issue/SUP-7") == "read");
	CHECK(Needs("DELETE", V + "issue/SUP-7") == "delete");
	CHECK(Needs("DELETE", V + "search/jql") == "delete");
}

TEST_CASE("paths that are not sent at all", "[request]") {
	const std::vector<std::string> bad {
	    "",
	    "/",
	    "/rest",
	    "rest/api/3/issue",
	    "/wiki/rest/api/content",
	    "/REST/api/3/issue",
	    "/_edge/tenant_info",
	    "https://acme.atlassian.net/rest/api/3/myself",
	    "//acme.atlassian.net/rest/api/3/myself",
	    "/rest/api/3/issue/../project/DEV",
	    "/rest/api/3/issue/..",
	    "/rest/api/3/./issue",
	    "/rest/api/3//issue",
	    "/rest/api/3/issue/%2e%2e/project",
	    "/rest/api/3/issue/%2E./x",
	    "/rest/api/3/issue%2f..",
	    "/rest/api/3/issue%2Farchive",
	    "/rest/api/3/issue%5c..",
	    "/rest/api/3/issue/%252e%252e",
	    "/rest/api/3/issue;x=1",
	    "/rest/api/3/issue/..%3b/x",
	    "/rest/api/3/issue%00",
	    "/rest/api/3/issue%0d%0aHost:x",
	    "/rest/api/3/issue%7F",
	    "/rest/api/3/issue\\..",
	    "/rest/api/3/issue?x=1",
	    "/rest/api/3/issue#x",
	    "/rest/api/3/issue x",
	    "/rest/api/3/issue\t",
	    "/rest/api/3/issue\r\nX: y",
	    std::string("/rest/api/3/issue\0x", 19),
	    "/rest/api/3/issue\x7f",
	    "/rest/api/3/issue/M\xc3\xbcller",
	    "/rest/api/3/issue%",
	    "/rest/api/3/issue%2",
	    "/rest/api/3/issue%zz",
	};
	for (auto &path : bad) {
		INFO(path);
		CHECK(PathMistake(path) != "");
		for (auto access : ACCESSES) {
			for (auto method : {"GET", "POST", "PUT", "DELETE"}) {
				CHECK_FALSE(MaySend(access, method, path));
			}
		}
	}
	for (auto good : {"/rest/api/3/myself", "/rest/api/3/issue/SUP-7/properties/sla.due..x",
	                  "/rest/api/3/issue/SUP-7/properties/a%20b%C3%BC", "/rest/api/3/issue/"}) {
		INFO(good);
		CHECK(PathMistake(good) == "");
	}
}

TEST_CASE("the reason names what is wrong", "[request]") {
	CHECK(PathMistake("https://acme.atlassian.net/rest/api/3/myself") ==
	      "give the path on the site, not a URL: it starts with /rest/");
	CHECK(PathMistake("/rest/api/3/user?accountId=1") ==
	      "put the query string into params := MAP {'name': 'value'}; the values are encoded for you");
	CHECK(PathMistake("/wiki/x") == "the path must start with /rest/, as in /rest/api/3/myself");
	CHECK(PathMistake("/rest/a b") == "the path must not contain spaces, control characters, non-ASCII characters, "
	                                  "'\\' or '#': encode them, as in %20");
	CHECK(PathMistake("/rest/a/../b") ==
	      "the path must not contain /.: a server could read it as another path than the one written");
	CHECK(PathMistake("/rest/a%") == "the path has a % that two hex digits do not follow");
}

// What no server may read as another path: every accepted path still means itself after one decoding.
TEST_CASE("any accepted path stays where it is when it is decoded", "[request][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	const std::vector<std::string> pieces {"/",   ".", "..", "%",       "2",  "e",    "f",   "5",   "c",   "0",
	                                       "a",   ";", "?",  "#",       "\\", " ",    "%2e", "%2F", "%25", "issue",
	                                       "SUP", "-", "1",  "archive", "\n", "\xc3", "%0a", "%5C", "%3B", ":"};
	int accepted = 0;
	for (int i = 0; i < FuzzRounds(50000); i++) {
		const auto path = "/rest/" + rng.Text(pieces, 8);
		if (!PathMistake(path).empty()) {
			continue;
		}
		accepted++;
		std::string decoded;
		for (size_t pos = 0; pos < path.size(); pos++) {
			if (path[pos] == '%') {
				REQUIRE(pos + 2 < path.size());
				decoded += static_cast<char>(std::stoi(path.substr(pos + 1, 2), nullptr, 16));
				pos += 2;
			} else {
				decoded += path[pos];
			}
		}
		INFO(path);
		REQUIRE(std::count(decoded.begin(), decoded.end(), '/') == std::count(path.begin(), path.end(), '/'));
		REQUIRE(decoded.find("/.") == std::string::npos);
		REQUIRE(decoded.find("//") == std::string::npos);
		REQUIRE(decoded.find_first_of("\\;") == std::string::npos);
		REQUIRE(std::none_of(decoded.begin(), decoded.end(),
		                     [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }));
	}
	CHECK(accepted > 0);
}

namespace {

const std::string EDIT = V + "issue/SUP-7";
const std::string TRANSITION = V + "issue/10001/transitions";

//! Empty, or why the body needs ALLOW_DELETE, for an edit and for a transition alike.
std::string Body(const std::string &body) {
	const auto edit = BodyMistake("PUT", EDIT, body);
	CHECK(BodyMistake("POST", TRANSITION, body) == edit);
	return edit;
}

const std::string UNREADABLE = "the body is not valid JSON, so it cannot be seen whether it removes something";

std::string Twice(const std::string &key) {
	return "the body names '" + key + "' twice, and Jira may read the other one";
}

std::string Update(const std::string &field) {
	return "update." + field + " may only add: anything else removes or replaces what is there";
}

std::string Field(const std::string &field) {
	return "fields." + field + " replaces what is there; add with update." + field;
}

const std::vector<std::string> GUARDED {"comment", "worklog", "issuelinks", "attachment"};

} // namespace

TEST_CASE("harmless edits pass", "[body]") {
	for (auto body : {
	         "",
	         "{}",
	         R"({"fields":{"summary":"New","labels":["a"],"description":null}})",
	         R"({"update":{"labels":[{"add":"a"},{"remove":"b"}]}})",
	         R"({"update":{"labels":[{"set":["a"]}],"components":[{"remove":{"name":"Pump"}}]}})",
	         R"({"update":{"comment":[{"add":{"body":"x"}},{"add":{"body":"y"}}]}})",
	         R"({"update":{"worklog":[{"add":{"timeSpent":"1h"}}],"issuelinks":[{"add":{}}],"attachment":[{"add":{}}]}})",
	         R"({"update":{"comment":[]}})",
	         R"({"update":null,"fields":null})",
	         R"({"transition":{"id":"31"},"fields":{"resolution":{"name":"Done"}},"update":{"comment":[{"add":{}}]}})",
	         // the same key in different objects is no repetition, and a value is no key
	         R"({"fields":{"a":{"id":"1"},"b":{"id":"2"}},"x":[{"id":1},{"id":2}]})",
	         R"({"fields":{"summary":"update comment remove"}})",
	     }) {
		INFO(body);
		CHECK(Body(body) == "");
	}
}

TEST_CASE("comments, worklogs, links and attachments may only be added by update", "[body]") {
	for (auto &field : GUARDED) {
		for (std::string verb : {"remove", "set", "edit", "copy", "Add", "add ", "delete", ""}) {
			const auto body = R"({"update":{")" + field + R"(":[{")" + verb + R"(":{"id":"1"}}]}})";
			INFO(body);
			CHECK(Body(body) == Update(field));
		}
		// behind an add, beside an add, and in a shape that Jira does not document
		for (std::string ops : {R"([{"add":{}},{"remove":{"id":"1"}}])", R"([{"add":{},"remove":{"id":"1"}}])",
		                        R"({"remove":{"id":"1"}})", R"({"add":{}})", "null", R"("remove")", "[1]", R"(["add"])",
		                        "[[]]", "[null]"}) {
			const auto body = R"({"update":{")" + field + R"(":)" + ops + "}}";
			INFO(body);
			CHECK(Body(body) == Update(field));
		}
	}
	// however the field is written, and beside a harmless one
	CHECK(Body(R"({"update":{"Comment":[{"remove":{}}]}})") == Update("comment"));
	CHECK(Body(R"({"Update":{"WORKLOG":[{"remove":{}}]}})") == Update("worklog"));
	CHECK(Body(R"({"update":{"labels":[{"add":"a"}],"issuelinks":[{"remove":{}}]}})") == Update("issuelinks"));
	// an update of another shape says nothing that could be checked
	for (auto body : {R"({"update":[]})", R"({"update":1})", R"({"update":"comment"})"}) {
		INFO(body);
		CHECK(Body(body) == "update is not an object, so it cannot be seen whether it removes something");
	}
}

TEST_CASE("comments, worklogs, links and attachments do not stand in fields", "[body]") {
	for (auto &field : GUARDED) {
		for (std::string value : {"[]", "null", R"({"comments":[]})"}) {
			const auto body = R"({"fields":{"summary":"x",")" + field + R"(":)" + value + "}}";
			INFO(body);
			CHECK(Body(body) == Field(field));
		}
	}
	CHECK(Body(R"({"fields":{"IssueLinks":[]}})") == Field("issuelinks"));
	CHECK(Body(R"({"FIELDS":{"attachment":[]}})") == Field("attachment"));
	CHECK(Body(R"({"fields":[]})") == "fields is not an object, so it cannot be seen whether it removes something");
}

TEST_CASE("an update further down is read too", "[body]") {
	CHECK(Body(R"({"transition":{"id":"1","update":{"comment":[{"remove":{}}]}}})") == Update("comment"));
	CHECK(Body(R"({"a":[{"b":{"update":{"worklog":[{"set":[]}]}}}]})") == Update("worklog"));
	CHECK(Body(R"({"update":{"update":{"comment":[{"remove":{}}]}}})") == Update("comment"));
	CHECK(Body(R"({"x":{"fields":{"comment":[]}}})") == Field("comment"));
}

TEST_CASE("an escaped key is the key", "[body]") {
	CHECK(Body(R"({"\u0075pdate":{"comment":[{"remove":{}}]}})") == Update("comment"));
	CHECK(Body(R"({"update":{"\u0063omment":[{"remove":{}}]}})") == Update("comment"));
	CHECK(Body(R"({"update":{"comment":[{"\u0072emove":{}}]}})") == Update("comment"));
	CHECK(Body(R"({"\u0066ields":{"work\u006cog":[]}})") == Field("worklog"));
	CHECK(Body(R"({"update":{},"upd\u0061te":{}})") == Twice("update"));
	CHECK(Body(R"({"update":{"comment":[{"add":{},"\u0061dd":{}}]}})") == Twice("add"));
}

TEST_CASE("a key that stands twice at any level", "[body]") {
	CHECK(Body(R"({"update":{"comment":[{"add":{}}]},"update":{}})") == Twice("update"));
	CHECK(Body(R"({"update":{"comment":[{"remove":{}}],"comment":[{"add":{}}]}})") == Twice("comment"));
	CHECK(Body(R"({"fields":{"summary":"a","summary":"b"}})") == Twice("summary"));
	CHECK(Body(R"({"a":[1,[{"b":{"c":1,"d":2,"c":3}}]]})") == Twice("c"));
	CHECK(Body(R"([{"id":1,"id":2}])") == Twice("id"));
	CHECK(Body(R"({"":1,"":2})") == Twice(""));
	// a NUL does not end a key
	CHECK(Body(R"({"a\u0000b":1,"a\u0000c":2})") == "");
	CHECK(Body(R"({"update\u0000":{"comment":[{"remove":{}}]}})") == "");
}

TEST_CASE("a body that cannot be read is not sent", "[body]") {
	for (std::string body : {" ", "{", "}", "{\"update\":{}", "{} {}", "{}x", "{'a':1}", "{a:1}", "{\"a\":1,}", "NaN",
	                         "{\"a\":Infinity}", "/**/{}", "\xEF\xBB\xBF{}", "{\"\\ud800\":1}", "{\"a\":\"\xFF\"}",
	                         "update=1"}) {
		INFO(body);
		CHECK(Body(body) == UNREADABLE);
	}
	CHECK(Body(std::string("{}\0{\"update\":1}", 15)) == UNREADABLE);
}

TEST_CASE("deep nesting does not overflow, and is read to the end", "[body]") {
	const size_t depth = 200000;
	std::string open, close;
	for (size_t i = 0; i < depth; i++) {
		open += R"({"a":[)";
		close += "]}";
	}
	CHECK(Body(open + close) == "");
	CHECK(Body(open + R"({"update":{"comment":[{"remove":{}}]}})" + close) == Update("comment"));
	CHECK(Body(open + R"({"k":1,"k":2})" + close) == Twice("k"));
	CHECK(Body(open) == UNREADABLE);
}

TEST_CASE("which requests have their body read", "[body]") {
	const std::string removes = R"({"update":{"comment":[{"remove":{}}]}})";
	for (auto path : {"issue/sup-7", "issue/10001", "issue/SUP-7/transitions"}) {
		INFO(path);
		CHECK(BodyMistake(path == std::string("issue/SUP-7/transitions") ? "POST" : "PUT", V + path, removes) != "");
	}
	// an issue that does not exist yet has nothing to lose, but a key twice is refused in every write
	CHECK(BodyMistake("POST", V + "issue", removes) == "");
	CHECK(BodyMistake("POST", V + "issue/bulk", R"({"issueUpdates":[{"fields":{"comment":[]}}]})") == "");
	CHECK(BodyMistake("POST", V + "issue", R"({"fields":{},"fields":{}})") == Twice("fields"));
	CHECK(BodyMistake("PUT", V + "issue/SUP-7/comment/1", R"({"body":1,"body":2})") == Twice("body"));
	CHECK(BodyMistake("PUT", V + "issue/SUP-7/comment/1", "{") == UNREADABLE);
	CHECK(BodyMistake("POST", V + "issue/SUP-7/watchers", R"("5b10ac8d82e05b22cc7d4ef5")") == "");
	CHECK(BodyMistake("POST", V + "issue/SUP-7/votes", "") == "");
	// reads change nothing, and GET and DELETE are decided by their method
	CHECK(BodyMistake("POST", V + "search/jql", R"({"jql":"a","jql":"b"})") == "");
	CHECK(BodyMistake("GET", EDIT, "{") == "");
	CHECK(BodyMistake("DELETE", EDIT, "{") == "");
}

TEST_CASE("any body gets an answer", "[body][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(5000); i++) {
		const auto body = rng.Text({"{", "}", "[", "]", ":", ",", R"("update")", R"("comment")", R"("fields")",
		                            R"("remove")", R"("add")", "1", "null", "\\", "\"", "\xFF", " "},
		                           16);
		REQUIRE_NOTHROW(BodyMistake("PUT", EDIT, body));
	}
}
