#include <catch2/catch_test_macros.hpp>
#include "jira_site_api.hpp"
#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "random_input.hpp"

#include <functional>
#include <stdexcept>

using namespace duckdb::jira;
using datazoo::http::ParseUrl;
using datazoo::http::Repeat;
using duckdb_yyjson::yyjson_arr_get;
using duckdb_yyjson::yyjson_arr_size;

static const std::string SITE = "https://acme.atlassian.net";

static std::unique_ptr<SiteApi> Api() {
	return CloudApi(ParseUrl(SITE).origin);
}

//! A read: one line for the method, the target and the body, after what holds for each of them.
static std::string Read(const Request &r) {
	CHECK(r.repeat == Repeat::SAFE);
	CHECK(r.origin.Base() == SITE);
	CHECK(r.headers == datazoo::http::HeaderList {{"Accept", "application/json"}});
	CHECK(r.content_type == (r.body.empty() ? "" : "application/json"));
	ValidateRequest(r);
	return r.method + " " + r.target + (r.body.empty() ? "" : " " + r.body);
}

TEST_CASE("what describes the site", "[site_api]") {
	auto api = Api();
	CHECK(Read(api->Myself()) == "GET /rest/api/3/myself");
	CHECK(Read(api->Fields()) == "GET /rest/api/3/field");
	CHECK(Read(api->List(SiteList::STATUSES, 0)) == "GET /rest/api/3/status");
	CHECK(Read(api->List(SiteList::ISSUE_TYPES, 0)) == "GET /rest/api/3/issuetype");
	CHECK(Read(api->List(SiteList::PRIORITIES, 0)) == "GET /rest/api/3/priority/search?startAt=0&maxResults=50");
	CHECK(Read(api->List(SiteList::RESOLUTIONS, 50)) == "GET /rest/api/3/resolution/search?startAt=50&maxResults=50");
	CHECK(Read(api->List(SiteList::PROJECTS, 100)) ==
	      "GET /rest/api/3/project/search?startAt=100&maxResults=100&expand=lead");
	CHECK(Read(api->List(SiteList::USERS, 1000)) == "GET /rest/api/3/users/search?startAt=1000&maxResults=1000");
	CHECK(Read(api->List(SiteList::BOARDS, 7)) == "GET /rest/agile/1.0/board?startAt=7&maxResults=50");
}

TEST_CASE("projects whose issues the user may see, archived ones too", "[site_api]") {
	CHECK(Read(Api()->ProjectsToBrowse(99)) ==
	      "GET /rest/api/3/project/search?startAt=99&maxResults=100&status=live&status=archived&action=browse");
}

TEST_CASE("a list that comes whole has no second page", "[site_api]") {
	// whoever asks for it would get the same rows for ever
	CHECK_THROWS_AS(Api()->List(SiteList::STATUSES, 50), std::logic_error);
	CHECK_THROWS_AS(Api()->List(SiteList::ISSUE_TYPES, 1), std::logic_error);
}

TEST_CASE("the gateway gives priorities as a whole list only", "[site_api]") {
	// there /priority/search asks for manage:jira-configuration, the permission of an administrator (J-192)
	const SiteBase base(ParseUrl("https://api.atlassian.com").origin, "/ex/jira/1324a887-45db-4bf4-a1e2-0a1b2c3d4e5f");
	auto gateway = CloudApi(base);
	CHECK(gateway->List(SiteList::PRIORITIES, 0).target == base.prefix + "/rest/api/3/priority");
	CHECK_THROWS_AS(gateway->List(SiteList::PRIORITIES, 1), std::logic_error);
	CHECK_FALSE(gateway->HasPages(SiteList::PRIORITIES));
	CHECK(Api()->HasPages(SiteList::PRIORITIES));
	for (auto what : {SiteList::RESOLUTIONS, SiteList::PROJECTS, SiteList::USERS, SiteList::BOARDS}) {
		CHECK((gateway->HasPages(what) && Api()->HasPages(what)));
	}
	for (auto what : {SiteList::STATUSES, SiteList::ISSUE_TYPES}) {
		CHECK_FALSE((gateway->HasPages(what) || Api()->HasPages(what)));
	}
}

TEST_CASE("search", "[site_api]") {
	SearchRequest s;
	s.jql = "project = DEV ORDER BY created ASC";
	CHECK(
	    Read(Api()->Search(s)) ==
	    R"(POST /rest/api/3/search/jql {"jql":"project = DEV ORDER BY created ASC","maxResults":5000,"fields":["id"]})");
	s.token = "Ch0j+/=";
	s.fields = {"summary", "customfield_10016"};
	s.reconcile = {"10001", "10002"};
	s.max = 100;
	CHECK(Read(Api()->Search(s)) == R"(POST /rest/api/3/search/jql {"jql":"project = DEV ORDER BY created ASC",)"
	                                R"("maxResults":100,"fields":["summary","customfield_10016"],)"
	                                R"("nextPageToken":"Ch0j+/=","reconcileIssues":[10001,10002]})");
	s.reconcile = {"DEV-1"}; // Jira wants numbers
	CHECK_THROWS_AS(Api()->Search(s), std::invalid_argument);
}

TEST_CASE("issues, checks and counts", "[site_api]") {
	auto api = Api();
	CHECK(Read(api->Fetch({"10001", "SUP-7"}, {"summary"})) ==
	      R"(POST /rest/api/3/issue/bulkfetch {"issueIdsOrKeys":["10001","SUP-7"],"fields":["summary"]})");
	// without fields Jira sends all of them, and at most 100 issues
	CHECK(Read(api->Fetch({"10001"}, {})) ==
	      R"(POST /rest/api/3/issue/bulkfetch {"issueIdsOrKeys":["10001"],"fields":["id"]})");
	CHECK(Read(api->CheckJql({"a = 1", "b = \"x\""})) ==
	      R"(POST /rest/api/3/jql/parse?validation=strict {"queries":["a = 1","b = \"x\""]})");
	CHECK(Read(api->Count("project = DEV")) == R"(POST /rest/api/3/search/approximate-count {"jql":"project = DEV"})");
}

TEST_CASE("what belongs to a project, a board or an issue", "[site_api]") {
	auto api = Api();
	CHECK(Read(api->OfProject("10000", true, 0)) == "GET /rest/api/3/project/10000/version?startAt=0&maxResults=50");
	CHECK(Read(api->OfProject("10000", false, 50)) ==
	      "GET /rest/api/3/project/10000/component?startAt=50&maxResults=50");
	CHECK(Read(api->Sprints("3", 50)) == "GET /rest/agile/1.0/board/3/sprint?startAt=50&maxResults=50");
	CHECK(Read(api->OfIssue("10001", true, 100)) == "GET /rest/api/3/issue/10001/comment?startAt=100&maxResults=100");
	CHECK(Read(api->OfIssue("SUP-7", false, 0)) == "GET /rest/api/3/issue/SUP-7/worklog?startAt=0&maxResults=5000");
	CHECK(Read(api->Changelogs({"10001", "10002"}, {}, "")) ==
	      R"(POST /rest/api/3/changelog/bulkfetch {"issueIdsOrKeys":["10001","10002"]})");
	CHECK(Read(api->Changelogs({"10001"}, {"status"}, "MjA=")) ==
	      R"(POST /rest/api/3/changelog/bulkfetch {"issueIdsOrKeys":["10001"],"fieldIds":["status"],)"
	      R"("nextPageToken":"MjA="})");
}

TEST_CASE("an id in a path is data, never a path", "[site_api]") {
	auto api = Api();
	for (std::string bad : {"", ".", "..", "../../rest/api/3/serverInfo", "1/2", "1?x=1", "1#x", "1%2f2", "1 2",
	                        "1\r\nX: y", "1&a=b", "1;a", "1\\2", "\xC3\xBC", "ab.c"}) {
		INFO("'" << bad << "'");
		CHECK_THROWS_AS(api->OfProject(bad, true, 0), std::invalid_argument);
		CHECK_THROWS_AS(api->OfProject(bad, false, 0), std::invalid_argument);
		CHECK_THROWS_AS(api->Sprints(bad, 0), std::invalid_argument);
		CHECK_THROWS_AS(api->OfIssue(bad, true, 0), std::invalid_argument);
		CHECK_THROWS_AS(api->OfIssue(bad, false, 0), std::invalid_argument);
	}
	CHECK_THROWS_AS(api->OfIssue(std::string("1\0", 2), true, 0), std::invalid_argument);
}

TEST_CASE("any text arrives in a body as it is", "[site_api][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	auto api = Api();
	const std::vector<std::string> pieces {
	    "\"", "\\",      "/", "\n", "\t",  std::string("\0", 1), "\x1F", "\x7F", "ü", "\xF0\x9F\x98\x80", "a", "}", "]",
	    ",",  "\\u0022", " ", "'",  "%2f", "\xE2\x80\xA8"};
	for (int i = 0; i < FuzzRounds(2000); i++) {
		const auto text = rng.Text(pieces, 12), other = rng.Text(pieces, 12);
		SearchRequest s;
		s.jql = text;
		s.token = other;
		s.fields = {text, other};
		const auto sent = api->Search(s);
		auto search = ReadJson(sent.body);
		REQUIRE(search);
		REQUIRE(JsonText(JsonRoot(search), "jql") == text);
		REQUIRE(JsonText(JsonRoot(search), "nextPageToken") == other);
		REQUIRE(JsonText(yyjson_arr_get(JsonMember(JsonRoot(search), "fields"), 1)) == other);

		auto fetch = ReadJson(api->Fetch({text, other}, {other}).body);
		auto ids = JsonMember(JsonRoot(fetch), "issueIdsOrKeys");
		REQUIRE(yyjson_arr_size(ids) == 2);
		REQUIRE(JsonText(yyjson_arr_get(ids, 0)) == text);
		REQUIRE(JsonText(yyjson_arr_get(JsonMember(JsonRoot(fetch), "fields"), 0)) == other);

		auto check = ReadJson(api->CheckJql({text}).body), count = ReadJson(api->Count(text).body);
		REQUIRE(JsonText(yyjson_arr_get(JsonMember(JsonRoot(check), "queries"), 0)) == text);
		REQUIRE(JsonText(JsonRoot(count), "jql") == text);

		auto changes = ReadJson(api->Changelogs({text}, {other}, text).body);
		REQUIRE(JsonText(yyjson_arr_get(JsonMember(JsonRoot(changes), "issueIdsOrKeys"), 0)) == text);
		REQUIRE(JsonText(yyjson_arr_get(JsonMember(JsonRoot(changes), "fieldIds"), 0)) == other);
		REQUIRE(JsonText(JsonRoot(changes), "nextPageToken") == text);
	}
}

TEST_CASE("text that JSON cannot carry is an error, not an empty body", "[site_api]") {
	auto api = Api();
	const std::string bad = "a\xFF";
	SearchRequest s;
	s.jql = bad;
	CHECK_THROWS_AS(api->Search(s), std::invalid_argument);
	CHECK_THROWS_AS(api->Fetch({bad}, {"summary"}), std::invalid_argument);
	CHECK_THROWS_AS(api->CheckJql({bad}), std::invalid_argument);
	CHECK_THROWS_AS(api->Count(bad), std::invalid_argument);
	CHECK_THROWS_AS(api->Changelogs({bad}, {}, ""), std::invalid_argument);
}

TEST_CASE("a request of the user's own", "[site_api]") {
	auto api = Api();
	auto get = api->Raw("GET", "/rest/api/3/issue/SUP-7?fields=summary,a%20b", "");
	CHECK(Read(get) == "GET /rest/api/3/issue/SUP-7?fields=summary,a%20b");

	auto post = api->Raw("POST", "/rest/api/3/issue", R"({"fields":{}})");
	CHECK((post.method == "POST" && post.target == "/rest/api/3/issue" && post.body == R"({"fields":{}})"));
	CHECK(post.content_type == "application/json");
	// nobody knows what it does: it goes out twice only if it did not run
	for (auto method : {"POST", "PUT", "DELETE", "PATCH"}) {
		CHECK(api->Raw(method, "/rest/api/3/issue/1", "").repeat == Repeat::NOT_PROCESSED_ONLY);
	}
	CHECK(api->Raw("DELETE", "/rest/api/3/issue/1", "").content_type.empty());

	// whatever the path looks like, it goes to this site
	for (auto path : {"//evil.example.com/rest/", "/\\evil.example.com", "/@evil.example.com/"}) {
		CHECK(api->Raw("GET", path, "").origin.Base() == SITE);
		CHECK(api->Raw("GET", path, "").target == path);
	}
	for (auto path :
	     {"", "https://evil.example.com/rest/api/3/myself", "rest/api/3/myself", "/rest/a b", "/rest/\r\nX: y"}) {
		INFO(path);
		CHECK_THROWS_AS(api->Raw("GET", path, ""), std::invalid_argument);
	}
	CHECK_THROWS_AS(api->Raw("GET /x HTTP/1.1\r\n", "/rest/api/3/myself", ""), std::invalid_argument);
}

TEST_CASE("on the gateway every request has the prefix before its path", "[site_api]") {
	const std::string prefix = "/ex/jira/1324a887-45db-4bf4-a1e2-0a1b2c3d4e5f";
	const SiteBase base(ParseUrl("https://api.atlassian.com").origin, prefix);
	auto api = CloudApi(base);
	auto plain = Api();
	SearchRequest search;
	search.jql = "project = DEV";
	const std::vector<std::pair<Request, Request>> pairs = {
	    {api->Myself(), plain->Myself()},
	    {api->Fields(), plain->Fields()},
	    {api->List(SiteList::STATUSES, 0), plain->List(SiteList::STATUSES, 0)},
	    {api->List(SiteList::ISSUE_TYPES, 0), plain->List(SiteList::ISSUE_TYPES, 0)},
	    {api->List(SiteList::RESOLUTIONS, 0), plain->List(SiteList::RESOLUTIONS, 0)},
	    {api->List(SiteList::PROJECTS, 0), plain->List(SiteList::PROJECTS, 0)},
	    {api->List(SiteList::USERS, 0), plain->List(SiteList::USERS, 0)},
	    {api->List(SiteList::BOARDS, 0), plain->List(SiteList::BOARDS, 0)},
	    {api->Search(search), plain->Search(search)},
	    {api->Fetch({"DEV-1"}, {}), plain->Fetch({"DEV-1"}, {})},
	    {api->CheckJql({"a"}), plain->CheckJql({"a"})},
	    {api->Count("a"), plain->Count("a")},
	    {api->OfProject("1", true, 0), plain->OfProject("1", true, 0)},
	    {api->Sprints("1", 0), plain->Sprints("1", 0)},
	    {api->OfIssue("1", true, 0), plain->OfIssue("1", true, 0)},
	    {api->Changelogs({"1"}, {}, ""), plain->Changelogs({"1"}, {}, "")},
	    {api->ProjectsToBrowse(0), plain->ProjectsToBrowse(0)},
	    {api->AttachmentContent("1"), plain->AttachmentContent("1")},
	    {api->Raw("DELETE", "/rest/api/3/issue/1", ""), plain->Raw("DELETE", "/rest/api/3/issue/1", "")},
	};
	for (auto &pair : pairs) {
		INFO(pair.second.target);
		CHECK(pair.first.origin.Base() == "https://api.atlassian.com");
		CHECK(pair.first.target == prefix + pair.second.target);
		CHECK(pair.first.method == pair.second.method);
		CHECK(pair.first.body == pair.second.body);
		CHECK(pair.first.repeat == pair.second.repeat);
		CHECK(base.Covers(pair.first));
		CHECK(base.Shown(pair.first.target) == SiteBase().Shown(pair.second.target));
	}
	// without its slash a path would go on in the cloud id
	CHECK_THROWS_AS(api->Raw("GET", "0/rest/api/3/myself", ""), std::invalid_argument);
	CHECK_THROWS_AS(api->Raw("GET", "", ""), std::invalid_argument);
}

TEST_CASE("the bytes of a file come from the site itself", "[site_api]") {
	const auto request = Api()->AttachmentContent("10001");
	CHECK(request.method == "GET");
	CHECK(request.target == "/rest/api/3/attachment/content/10001?redirect=false");
	CHECK(request.repeat == Repeat::SAFE);
	ValidateRequest(request);
	// an id from an answer never becomes a path of its own
	CHECK_THROWS(Api()->AttachmentContent("1/../2?x"));
}
