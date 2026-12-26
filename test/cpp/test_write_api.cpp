#include <catch2/catch_test_macros.hpp>
#include "jira_write_api.hpp"

#include <stdexcept>

using namespace duckdb::jira;
using datazoo::http::ParseUrl;
using datazoo::http::Repeat;

namespace {

const std::string SITE = "https://acme.atlassian.net";

std::unique_ptr<WriteApi> Api() {
	return CloudWriteApi(ParseUrl(SITE).origin);
}

std::string Line(const Request &r) {
	CHECK(r.origin.Base() == SITE);
	CHECK(r.content_type == (r.body.empty() ? "" : "application/json"));
	ValidateRequest(r);
	return r.method + " " + r.target + (r.body.empty() ? "" : " " + r.body);
}

//! What changes something goes out a second time only if Jira did not take the first.
std::string Write(const Request &r) {
	CHECK(r.repeat == Repeat::NOT_PROCESSED_ONLY);
	return Line(r);
}

std::string Read(const Request &r) {
	CHECK(r.repeat == Repeat::SAFE);
	return Line(r);
}

} // namespace

TEST_CASE("the requests that change Jira", "[write_api]") {
	auto api = Api();
	CHECK(Write(api->Create(R"({"issueUpdates":[]})")) == R"(POST /rest/api/3/issue/bulk {"issueUpdates":[]})");
	CHECK(Write(api->Edit("10001", "{}", false)) == "PUT /rest/api/3/issue/10001?returnIssue=true {}");
	CHECK(Write(api->Edit("10001", "{}", true)) == "PUT /rest/api/3/issue/10001?returnIssue=true&notifyUsers=false {}");
	CHECK(Write(api->Transit("10001", "{}")) == "POST /rest/api/3/issue/10001/transitions {}");
	CHECK(Write(api->Delete("10001")) == "DELETE /rest/api/3/issue/10001");
	CHECK(Write(api->Delete("SUP-7")) == "DELETE /rest/api/3/issue/SUP-7");
	CHECK(Write(api->Comment("10001", "{}")) == "POST /rest/api/3/issue/10001/comment {}");
	CHECK(Write(api->Worklog("10001", "{}", false)) == "POST /rest/api/3/issue/10001/worklog {}");
	CHECK(Write(api->Worklog("10001", "{}", true)) == "POST /rest/api/3/issue/10001/worklog?notifyUsers=false {}");
}

TEST_CASE("links", "[write_api]") {
	auto api = Api();
	CHECK(Write(api->Link("{}")) == "POST /rest/api/3/issueLink {}");
	CHECK(Read(api->LinkTypes()) == "GET /rest/api/3/issueLinkType");
}

TEST_CASE("the reads that only a COMMIT needs", "[write_api]") {
	auto api = Api();
	CHECK(Read(api->Permissions("10000")) ==
	      "GET /rest/api/3/mypermissions?projectId=10000&permissions=ADMINISTER_PROJECTS,ADMINISTER");
	CHECK(Read(api->Project("10000")) == "GET /rest/api/3/project/10000");
	CHECK(Read(api->Transitions("10001")) == "GET /rest/api/3/issue/10001/transitions?expand=transitions.fields");
	CHECK(Read(api->TransitionsOf({"10001", "10002"}, {"status", "project"})) ==
	      R"(POST /rest/api/3/issue/bulkfetch {"issueIdsOrKeys":["10001","10002"],"fields":["status","project"],)"
	      R"("expand":["transitions"]})");
	CHECK(Read(api->Marked({"10001"}, {"summary"})) ==
	      R"(POST /rest/api/3/issue/bulkfetch {"issueIdsOrKeys":["10001"],"fields":["summary"],)"
	      R"("properties":["duckdb-jira"]})");
	// without a field Jira would send all of them
	CHECK(Read(api->Marked({"10001"}, {})) ==
	      R"(POST /rest/api/3/issue/bulkfetch {"issueIdsOrKeys":["10001"],"fields":["id"],)"
	      R"("properties":["duckdb-jira"]})");
	const std::string lately = R"(POST /rest/api/3/search/jql {"jql":"project IN (10000, 10001) AND creator = )"
	                           R"(currentUser() AND created >= )"
	                           R"(\"-3m\" ORDER BY created DESC","fields":["summary","project","created"],)"
	                           R"("properties":["duckdb-jira"],"maxResults":100)";
	CHECK(Read(api->CreatedLately(3, {"10000", "10001"}, "")) == lately + "}");
	CHECK(Read(api->CreatedLately(3, {"10000", "10001"}, "Ch0j+/=")) == lately + R"(,"nextPageToken":"Ch0j+/="})");
	CHECK(Read(api->MarkedChildren("10001", true, 100)) ==
	      "GET /rest/api/3/issue/10001/comment?startAt=100&maxResults=100&expand=properties");
	CHECK(Read(api->MarkedChildren("10001", false, 0)) ==
	      "GET /rest/api/3/issue/10001/worklog?startAt=0&maxResults=5000&expand=properties");
}

TEST_CASE("only an id or key reaches a path", "[write_api]") {
	auto api = Api();
	for (std::string bad : {"", ".", "..", "bulk", "archive", "SUP", "SUP-", "007", "1.0", "-1", "1/2", "1?x=1",
	                        "1&deleteSubtasks=true", "1#x", "1%2f2", "1 2", "1\r\nX: y", "\xC3\xBC"}) {
		INFO("'" << bad << "'");
		CHECK_THROWS_AS(api->Edit(bad, "{}", false), std::invalid_argument);
		CHECK_THROWS_AS(api->Transit(bad, "{}"), std::invalid_argument);
		CHECK_THROWS_AS(api->Delete(bad), std::invalid_argument);
		CHECK_THROWS_AS(api->Comment(bad, "{}"), std::invalid_argument);
		CHECK_THROWS_AS(api->Worklog(bad, "{}", true), std::invalid_argument);
		CHECK_THROWS_AS(api->Permissions(bad), std::invalid_argument);
		CHECK_THROWS_AS(api->Project(bad), std::invalid_argument);
		CHECK_THROWS_AS(api->Transitions(bad), std::invalid_argument);
		CHECK_THROWS_AS(api->MarkedChildren(bad, true, 0), std::invalid_argument);
	}
	// a project is named by its id only; without one the search would go through the whole site
	CHECK_THROWS_AS(api->CreatedLately(3, {}, ""), std::invalid_argument);
	CHECK_THROWS_AS(api->CreatedLately(3, {"10000", "SUP"}, ""), std::invalid_argument);
	CHECK_THROWS_AS(api->CreatedLately(3, {"10000) OR (project = 1"}, ""), std::invalid_argument);
	CHECK_THROWS_AS(api->Permissions("SUP-7"), std::invalid_argument);
	CHECK_THROWS_AS(api->Project("SUP-7"), std::invalid_argument);
}
