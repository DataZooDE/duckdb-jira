// Where the requests of a login go, and what Atlassian answers about it (docs/design/login.md, 4 and 7).
#include <catch2/catch_test_macros.hpp>

#include "jira_gateway.hpp"

#include <stdexcept>

using namespace duckdb::jira;
using datazoo::http::Origin;
using datazoo::http::ParseUrl;
using datazoo::http::Request;
using datazoo::http::Response;

static const std::string CLOUD = "1324a887-45db-4bf4-a1e2-0a1b2c3d4e5f";
static const std::string PREFIX = "/ex/jira/" + CLOUD;

static Origin At(const std::string &url) {
	return ParseUrl(url).origin;
}

static SiteBase Gateway() {
	return SiteBase(At("https://api.atlassian.com"), PREFIX);
}

static Request To(const std::string &target, const std::string &origin = "https://api.atlassian.com") {
	Request request;
	request.origin = At(origin);
	request.target = target;
	return request;
}

TEST_CASE("the text of a base is its origin and prefix", "[gateway]") {
	CHECK(Gateway().Text() == "https://api.atlassian.com" + PREFIX);
	CHECK(SiteBase(At("https://acme.atlassian.net")).Text() == "https://acme.atlassian.net");
	CHECK(SiteBase(At("http://127.0.0.1:8080"), PREFIX).Text() == "http://127.0.0.1:8080" + PREFIX);
}

TEST_CASE("a base covers what is below its prefix", "[gateway]") {
	const auto base = Gateway();
	CHECK(base.Covers(To(PREFIX + "/rest/api/3/myself")));
	CHECK(base.Covers(To(PREFIX + "/rest/api/3/issue/DEV-1?expand=a/../b&x=%2e%2e")));
	CHECK(base.Covers(To(PREFIX + "/rest/api/3/issue/DEV-1/properties/a.b..c")));
	CHECK(SiteBase(At("https://acme.atlassian.net")).Covers(To("/rest/api/3/myself", "https://acme.atlassian.net")));
}

TEST_CASE("a base covers nothing else", "[gateway]") {
	const auto base = Gateway();
	CHECK_FALSE(base.Covers(To("/ex/jira/99999999-45db-4bf4-a1e2-0a1b2c3d4e5f/rest/api/3/myself")));
	CHECK_FALSE(base.Covers(To(PREFIX + "0/rest/api/3/myself")));
	CHECK_FALSE(base.Covers(To(PREFIX)));
	CHECK_FALSE(base.Covers(To(PREFIX + "?a=/")));
	CHECK_FALSE(base.Covers(To("/rest/api/3/myself")));
	for (const char *dots :
	     {"/../x", "/rest/../../x", "/rest/./api", "/rest/..", "/%2e%2e/x", "/%2E%2E/x", "/.%2e/x", "/%252e%252e/x",
	      "/rest%2f..%2fx", "/..;a=b/x", "/..%3b/x", "/..#/x", "/rest\\..\\x", "/rest%5c..%5cx"}) {
		INFO(dots);
		CHECK_FALSE(base.Covers(To(PREFIX + dots)));
		CHECK_FALSE(SiteBase(At("https://api.atlassian.com")).Covers(To(dots)));
	}
	CHECK_FALSE(base.Covers(To(PREFIX + "/rest/api/3/myself", "https://api.atlassian.com:444")));
	CHECK_FALSE(base.Covers(To(PREFIX + "/rest/api/3/myself", "http://api.atlassian.com:443")));
	CHECK_FALSE(base.Covers(To(PREFIX + "/rest/api/3/myself", "https://acme.atlassian.net")));
}

TEST_CASE("a path is shown without prefix and parameters", "[gateway]") {
	CHECK(Gateway().Shown(PREFIX + "/rest/api/3/myself?expand=groups") == "/rest/api/3/myself");
	CHECK(SiteBase(At("https://acme.atlassian.net")).Shown("/rest/api/3/myself?a=1") == "/rest/api/3/myself");
	// not below the prefix: nothing is cut off the front
	CHECK(Gateway().Shown(PREFIX + "0/rest?a") == PREFIX + "0/rest");
}

TEST_CASE("Atlassian's hosts, or the site on this computer", "[gateway]") {
	const auto real = HostsOf(At("https://acme.atlassian.net"));
	CHECK(real.login.Base() == "https://auth.atlassian.com");
	CHECK(real.api.Base() == "https://api.atlassian.com");
	for (const char *site : {"http://127.0.0.1:8123", "http://localhost:8123", "http://[::1]:8123"}) {
		const auto local = HostsOf(At(site));
		CHECK(local.login == At(site));
		CHECK(local.api == At(site));
	}
	CHECK(HostsOf(At("https://localhost.example.com")).api.Base() == "https://api.atlassian.com");
}

TEST_CASE("the gateway of a cloud id", "[gateway]") {
	const auto hosts = HostsOf(At("https://acme.atlassian.net"));
	CHECK(GatewayOf(hosts, CLOUD).Text() == "https://api.atlassian.com" + PREFIX);
	const std::string capitals = "1324A887-45DB-4BF4-A1E2-0A1B2C3D4E5F";
	CHECK(GatewayOf(hosts, capitals).prefix == "/ex/jira/" + capitals);
	for (const auto &bad :
	     {std::string("x/../y"), std::string(), CLOUD + "0", CLOUD.substr(1), CLOUD + "/..",
	      std::string("1324a887x45db-4bf4-a1e2-0a1b2c3d4e5f"), std::string("g324a887-45db-4bf4-a1e2-0a1b2c3d4e5f")}) {
		INFO(bad);
		CHECK_THROWS_AS(GatewayOf(hosts, bad), std::invalid_argument);
	}
}

TEST_CASE("Atlassian as a provider", "[gateway]") {
	const auto provider = AtlassianProvider(HostsOf(At("https://acme.atlassian.net")));
	CHECK(provider.name == "Atlassian");
	CHECK(provider.authorization_url == "https://auth.atlassian.com/authorize");
	CHECK(provider.token_url == "https://auth.atlassian.com/oauth/token");
	CHECK(provider.client_authentication == datazoo::oauth2::ClientAuthentication::BODY);
	CHECK(provider.format == datazoo::oauth2::TokenRequestFormat::JSON);
	CHECK_FALSE(provider.pkce);
	CHECK(provider.authorization_params ==
	      datazoo::oauth2::Params {{"audience", "api.atlassian.com"}, {"prompt", "consent"}});
	CHECK(provider.token_params.empty());
	CHECK_FALSE(provider.refresh_tokens_rotate);
	CHECK(provider.default_lifetime == 3600);
	const auto local = AtlassianProvider(HostsOf(At("http://127.0.0.1:8123")));
	CHECK(local.authorization_url == "http://127.0.0.1:8123/authorize");
	CHECK(local.token_url == "http://127.0.0.1:8123/oauth/token");
}

TEST_CASE("the sites of a grant", "[gateway]") {
	const auto request = GrantedSitesRequest(HostsOf(At("https://acme.atlassian.net")));
	CHECK(request.method == "GET");
	CHECK(request.origin.Base() == "https://api.atlassian.com");
	CHECK(request.target == "/oauth/token/accessible-resources");
	CHECK(request.repeat == datazoo::http::Repeat::SAFE);
	ValidateRequest(request);

	const auto sites = ParseGrantedSites(
	    R"([{"id":"11111111-45db-4bf4-a1e2-0a1b2c3d4e5f","url":"https://your-domain.atlassian.net","name":"other",)"
	    R"("scopes":["read:jira-work"]},)"
	    R"({"id":")" +
	    CLOUD +
	    R"(","url":"https://acme.atlassian.net","name":"acme","scopes":["read:jira-user","write:jira-work"]}])");
	REQUIRE(sites.size() == 2);
	const auto *ours = FindSite(sites, At("https://acme.atlassian.net"));
	REQUIRE(ours == &sites[1]);
	CHECK(ours->cloud_id == CLOUD);
	CHECK(ours->name == "acme");
	CHECK(ours->scopes == std::vector<std::string> {"read:jira-user", "write:jira-work"});
	CHECK(ParseGrantedSites("[]").empty());
}

TEST_CASE("only the site itself is found", "[gateway]") {
	std::vector<GrantedSite> sites(3);
	sites[0].url = "https://acme.atlassian.net.evil.example.com";
	sites[1].url = "http://acme.atlassian.net";
	sites[2].url = "not an address";
	CHECK(FindSite(sites, At("https://acme.atlassian.net")) == nullptr);
	CHECK(FindSite({}, At("https://acme.atlassian.net")) == nullptr);
}

TEST_CASE("what is not a list of sites", "[gateway]") {
	for (const char *bad : {"", "<html>", "{}", "[1]", R"([{"url":"https://acme.atlassian.net"}])", R"([{"id":"x"}])",
	                        R"([{"id":"x","url":"https://acme.atlassian.net","scopes":"read"}])",
	                        R"([{"id":"x","url":"https://acme.atlassian.net","scopes":[1]}])"}) {
		INFO(bad);
		CHECK_THROWS_AS(ParseGrantedSites(bad), std::invalid_argument);
	}
}

TEST_CASE("the cloud id of a site", "[gateway]") {
	const auto request = TenantInfoRequest(At("https://acme.atlassian.net"));
	CHECK(request.method == "GET");
	CHECK(request.origin.Base() == "https://acme.atlassian.net");
	CHECK(request.target == "/_edge/tenant_info");
	CHECK(request.repeat == datazoo::http::Repeat::SAFE);
	ValidateRequest(request);
	CHECK(ParseTenantInfo(R"({"cloudId":")" + CLOUD + R"("})") == CLOUD);
	for (const char *bad : {"", "<html>", "[]", "{}", R"({"cloudId":1})", R"({"cloudId":"x/../y"})"}) {
		INFO(bad);
		CHECK_THROWS_AS(ParseTenantInfo(bad), std::invalid_argument);
	}
}

static Response Answer(int status, const std::string &body, const std::string &type = "application/json") {
	Response answer;
	answer.status = status;
	answer.body = body;
	if (!type.empty()) {
		answer.headers.emplace_back("content-type", type);
	}
	return answer;
}

TEST_CASE("which 401 is worth a new token", "[gateway]") {
	CHECK(KindOf401(Answer(401, R"({"code":401,"message":"Unauthorized; scope does not match"})")) ==
	      Unauthorized::SCOPE);
	CHECK(KindOf401(Answer(401, R"({"code":401,"message":"Unauthorized; Scope Does Not Match"})")) ==
	      Unauthorized::SCOPE);
	CHECK(KindOf401(Answer(401, R"({"errorMessages":["scope does not match"],"errors":{}})")) == Unauthorized::SCOPE);
	CHECK(KindOf401(Answer(401, R"({"code":401,"message":"Unauthorized"})")) == Unauthorized::TOKEN);
	CHECK(KindOf401(Answer(401, R"({"errorMessages":["You are not authenticated."]})",
	                       "application/json;charset=UTF-8")) == Unauthorized::TOKEN);
	for (const auto &unclear :
	     {Answer(401, "<html>Sign in</html>", "text/html"), Answer(401, "<html>Sign in</html>"), Answer(401, "[]"),
	      Answer(401, ""), Answer(401, "Unauthorized", "text/plain"), Answer(401, "{}"),
	      Answer(401, R"({"message":"Unauthorized"})"), Answer(401, R"({"code":403,"message":"Forbidden"})"),
	      Answer(401, R"({"errorMessages":"no"})"),
	      Answer(401, R"({"code":401,"message":"Unauthorized"})", "text/html"),
	      Answer(401, R"({"code":401,"message":"Unauthorized"})", "")}) {
		INFO(unclear.body);
		CHECK(KindOf401(unclear) == Unauthorized::UNCLEAR);
	}
	CHECK(KindOf401(Answer(403, R"({"code":401,"message":"Unauthorized"})")) == Unauthorized::NONE);
	CHECK(KindOf401(Answer(200, "{}")) == Unauthorized::NONE);
}

TEST_CASE("a read takes a new token also for Jira's plain text, never for a page", "[gateway]") {
	CHECK(ReadWantsNewToken(Answer(401, R"({"code":401,"message":"Unauthorized"})")));
	CHECK(ReadWantsNewToken(Answer(401, "Client must be authenticated to access this resource.", "text/plain")));
	CHECK(ReadWantsNewToken(Answer(401, "", "")));
	CHECK_FALSE(ReadWantsNewToken(Answer(401, "<html>", "text/html")));
	CHECK_FALSE(ReadWantsNewToken(Answer(401, "  \n<!DOCTYPE html>", "text/plain")));
	CHECK_FALSE(ReadWantsNewToken(Answer(401, "Sign in", "Text/HTML; charset=utf-8")));
	CHECK_FALSE(ReadWantsNewToken(Answer(401, R"({"code":401,"message":"Unauthorized; scope does not match"})")));
	CHECK_FALSE(ReadWantsNewToken(Answer(200, "{}")));
}

TEST_CASE("may a login with these scopes write", "[gateway]") {
	CHECK(MayWrite(""));
	CHECK(MayWrite("read:jira-work write:jira-work"));
	CHECK(MayWrite("read:jira-work write:issue:jira"));
	CHECK(MayWrite("write:jira-work"));
	CHECK_FALSE(MayWrite("read:jira-work read:jira-user"));
	CHECK_FALSE(MayWrite("read:write:jira offline_access"));
}
