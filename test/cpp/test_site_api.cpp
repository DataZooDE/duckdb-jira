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

TEST_CASE("the bytes of a file come from the site itself", "[site_api]") {
	const auto request = Api()->AttachmentContent("10001");
	CHECK(request.method == "GET");
	CHECK(request.target == "/rest/api/3/attachment/content/10001?redirect=false");
	CHECK(request.repeat == Repeat::SAFE);
	ValidateRequest(request);
	// an id from an answer never becomes a path of its own
	CHECK_THROWS(Api()->AttachmentContent("1/../2?x"));
}
