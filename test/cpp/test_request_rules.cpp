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
