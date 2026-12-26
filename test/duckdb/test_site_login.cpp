// What jira_site_login.hpp promises for an API token and a service account: where requests go, whose they are, and that
// a token leaves only for the address it is for. Against the mock (run.sh), or a site that a test plays.
#include "between.hpp"
#include "jira_register.hpp"
#include "jira_site_login.hpp"
#include "jira_site_write.hpp"
#include "jira_write_api.hpp"
#include "site_db.hpp"

#include "../../datazoo-http/test/transport/site.hpp"

#include "datazoo/http_duckdb/query.hpp"

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;

namespace {

constexpr const char *ONE = "11111111-1111-4111-8111-111111111111";
constexpr const char *TWO = "22222222-2222-4222-8222-222222222222";
constexpr const char *TENANT = "/_edge/tenant_info";
constexpr const char *ELSEWHERE = "a request to another address than the site's";
constexpr const char *SERVICE = "mock-service-token";

//! With a secret of a service account for the mock, over an address of its own: what one test throttles slows down no
//! other.
struct RobotDb : Db {
	const std::shared_ptr<Between> between;
	explicit RobotDb(std::shared_ptr<Between> between_p = std::make_shared<Between>(Env("JIRA_MOCK_URL")))
	    : between(std::move(between_p)) {
		Robot("j");
	}
	void Robot(const string &name, const string &token = SERVICE, const string &site = string()) {
		Do("CREATE OR REPLACE SECRET " + name + " (TYPE jira, PROVIDER service_account, SITE '" +
		   (site.empty() ? between->Url() : site) + "', API_TOKEN '" + token + "')");
	}
	void App(const string &name, const string &provider, const string &id = "mock-service-client") {
		Do("CREATE OR REPLACE SECRET " + name + " (TYPE jira, PROVIDER " + provider + ", SITE '" + between->Url() +
		   "', CLIENT_ID '" + id + "', CLIENT_SECRET 'mock-service-secret')");
	}
	//! The next question for the cloud id is answered with that of the mock's other site: two sites behind one address,
	//! as at Atlassian.
	void NextIsSiteTwo() {
		Faults(string(R"([{"path": "/_edge/tenant_info", "set": {"cloudId": ")") + TWO + "\"}}]");
	}
	//! How often this text is in the mock's log.
	int Logged(const string &text) {
		const auto log = One("SELECT jira_mock('GET', '/__mock/requests')");
		int n = 0;
		for (auto at = log.find(text); at != string::npos; at = log.find(text, at + 1)) {
			n++;
		}
		return n;
	}
};

Request At(const Site &site, const string &target) {
	auto request = site.Api().Myself();
	request.target = target;
	return request;
}

std::unique_ptr<SiteWriter> WriterOf(Connection &con, const shared_ptr<Site> &site) {
	std::unique_ptr<SiteWriter> writer;
	In(con, [&](ClientContext &context) { writer.reset(new SiteWriter(context, site)); });
	return writer;
}

Credentials SecretOf(Connection &con, const string &name) {
	Credentials login;
	In(con, [&](ClientContext &context) { login = ReadSecret(context, name); });
	return login;
}

std::shared_ptr<LoginHttp> HttpOf(Connection &con, const string &secret) {
	std::shared_ptr<LoginHttp> login;
	In(con, [&](ClientContext &context) { login = LoginHttp::Open(context, ReadSecret(context, secret)); });
	return login;
}

string UrlOf(const site::Site &site) {
	auto url = site.Url();
	url.pop_back();
	return url;
}

const http::Canceller NEVER;

string NewIssue(const string &summary) {
	return R"({"issueUpdates": [{"fields": {"project": {"key": "DEV"}, "issuetype": {"name": "Task"}, "summary": ")" +
	       summary + R"("}}]})";
}

} // namespace

TEST_CASE("an API token goes to the site, a service account through the gateway", "[login]") {
	RobotDb db;
	db.Secret("p", "admin@example.com", "mock-token", db.between->Url());
	const auto person = Get(db.con, "p"), robot = Get(db.con, "j");
	const auto url = db.between->Url();
	CHECK_THAT(person->Base().Text(), Is(url));
	CHECK_THAT(person->Api().Myself().target, Is(MYSELF));
	CHECK_THAT(robot->Base().Text(), Is(url + "/ex/jira/" + ONE));
	CHECK_THAT(robot->Api().Myself().target, Is(string("/ex/jira/") + ONE + MYSELF));
	CHECK(robot->Login().origin == person->Login().origin); // what a user calls the site
	In(db.con, [&](ClientContext &context) {
		CHECK(robot->Me(context).account_id == "712020:b0000001");
		CHECK(person->Me(context).account_id == "712020:a0000001");
	});
	CHECK(db.Logged("\"gateway\"") == 1);
}

TEST_CASE("the cloud id is asked for once per instance and site", "[login]") {
	RobotDb db;
	db.Robot("k", "another-token");
	const auto j = Get(db.con, "j"), again = Get(db.con, "j"), k = Get(db.con, "k");
	CHECK(j->Base().Text() == k->Base().Text());
	CHECK(db.Asked(TENANT) == 1);
	Between site_two(Env("JIRA_MOCK_URL")); // not JIRA_MOCK_URL2: another test leaves a pause there
	db.Robot("two", SERVICE, site_two.Url());
	db.NextIsSiteTwo();
	CHECK_THAT(Get(db.con, "two")->Base().prefix, Is(string("/ex/jira/") + TWO));
	CHECK(db.Asked(TENANT) == 2);
	RobotDb other(db.between);
	Get(other.con, "j");
	CHECK(other.Asked(TENANT) == 1); // making an instance empties the log
}

TEST_CASE("what is remembered is shared by two secrets of one service account", "[login]") {
	RobotDb db;
	db.Robot("k");
	db.Robot("other", "another-token");
	db.Secret("p", "admin@example.com", SERVICE, db.between->Url());
	const auto j = Get(db.con, "j"), k = Get(db.con, "k"), other = Get(db.con, "other"), p = Get(db.con, "p");
	CHECK(j->SameLogin(*k));
	CHECK(&j->Names() == &k->Names());
	CHECK(&j->Columns() == &k->Columns());
	const auto now = std::chrono::steady_clock::now();
	j->Recent().Remember({"10001"}, now);
	CHECK(k->Recent().Of(now) == std::vector<std::string> {"10001"});
	for (auto &site : {other, p}) {
		CHECK_FALSE(j->SameLogin(*site));
		CHECK(&j->Names() != &site->Names());
		CHECK(site->Recent().Of(now).empty());
	}
}

TEST_CASE("the two names of a login", "[login]") {
	RobotDb db;
	db.Robot("k");
	db.Robot("other", "another-token");
	db.Secret("p", "admin@example.com", "mock-token", db.between->Url());
	db.Secret("q", "agent@example.com", "mock-token", db.between->Url());
	const auto of = [&](const string &secret) {
		std::shared_ptr<SiteLogin> login;
		In(db.con, [&](ClientContext &context) { login = SiteLogin::Of(context, ReadSecret(context, secret)); });
		CHECK(login->TokenIdentity() == login->MemoryIdentity()); // different only for a login in the browser
		CHECK(login->TokenIdentity().find("mock") == string::npos);
		CHECK(login->TokenIdentity() == TokenIdentityOf(SecretOf(db.con, secret)));
		return login->TokenIdentity();
	};
	CHECK(of("j") == of("k"));
	std::set<string> names {of("j"), of("other"), of("p"), of("q")};
	CHECK(names.size() == 4);

	// the names of logins that nobody can use yet, so that a replaced secret is noticed
	auto login = SecretOf(db.con, "j");
	const auto add = [&](const std::function<void(Credentials &)> &change) {
		change(login);
		CHECK(names.insert(TokenIdentityOf(login)).second);
	};
	add([](Credentials &c) { c.provider = "oauth_client_credentials", c.token = "", c.client_id = "app"; });
	add([](Credentials &c) { c.client_secret = "secret"; });
	add([](Credentials &c) { c.provider = "oauth_authorization_code"; });
	add([](Credentials &c) { c.login_id = "one"; });
	add([](Credentials &c) { c.login_id = "two"; });
	add([](Credentials &c) { c.client_id = "another app"; });
	add([](Credentials &c) { c.origin.port++; });
	// what a login in the browser does not depend on, or what it says of itself
	const auto same = TokenIdentityOf(login);
	login.client_secret = "a new one", login.granted_scope = "read:jira-work", login.account_id = "712020:a0000001";
	CHECK(TokenIdentityOf(login) == same);
}

TEST_CASE("a service account's login is a Bearer for the gateway", "[login]") {
	RobotDb db;
	In(db.con, [&](ClientContext &context) {
		const auto login = SiteLogin::Of(context, ReadSecret(context, "j"));
		const auto header = login->ForStatement(context);
		CHECK(header->For() == login->Base().origin);
		CHECK(header->Identity() == login->TokenIdentity());
		CHECK_THAT(header->Authorization("", NEVER), Is(string("Bearer ") + SERVICE));
		// there is no better one
		CHECK_THAT(header->Authorization(string("Bearer ") + SERVICE, NEVER), Is(string("Bearer ") + SERVICE));
		CHECK_THAT(login->Texts()->Redact(string("Bearer ") + SERVICE), Is("Bearer ***"));
		CHECK_THAT(login->Bodies()->Redact(string("Bearer ") + SERVICE), Is("Bearer ***"));
	});
	db.Secret("p", "admin@example.com", "mock-token", db.between->Url());
	In(db.con, [&](ClientContext &context) {
		const auto login = SiteLogin::Of(context, ReadSecret(context, "p"));
		CHECK_THAT(login->ForStatement(context)->Authorization("", NEVER),
		           Is("Basic " + http::Base64Encode("admin@example.com:mock-token")));
		// an e-mail address can be a value in a body
		const string text = "mock-token of admin@example.com, " + http::Base64Encode("admin@example.com:mock-token");
		CHECK_THAT(login->Texts()->Redact(text), Is("*** of ***, ***"));
		CHECK_THAT(login->Bodies()->Redact(text), Is("*** of admin@example.com, ***"));
	});
}

TEST_CASE("a login never leaves for another cloud id", "[login][address]") {
	RobotDb db;
	RobotDb second(db.between);
	const auto one = Get(db.con, "j");
	second.NextIsSiteTwo();
	const auto two = Get(second.con, "j");
	REQUIRE(one->Base().origin == two->Base().origin);
	REQUIRE_THAT(two->Base().prefix, Is(string("/ex/jira/") + TWO));
	// the token would be good there
	In(second.con, [&](ClientContext &context) { CHECK(two->Me(context, true).account_id == "712020:b0000001"); });
	db.Do("SELECT jira_mock('DELETE', '/__mock/requests')");

	const string prefix = string("/ex/jira/") + ONE;
	std::vector<Request> requests = {two->Api().Myself(),
	                                 At(*one, MYSELF), // the site itself: at the same address here
	                                 At(*one, prefix + "0" + MYSELF),
	                                 At(*one, prefix),
	                                 At(*one, prefix + "?a=" + MYSELF),
	                                 At(*one, prefix + "/../" + TWO + MYSELF),
	                                 At(*one, prefix + "/%2e%2E/" + TWO + MYSELF),
	                                 At(*one, "/ex/jira/")};
	requests.push_back(one->Api().Myself());
	requests.back().origin = http::ParseUrl(Env("JIRA_MOCK_URL")).origin;
	requests.push_back(two->Api().Search({}));
	const auto writer = WriterOf(db.con, one);
	std::unique_ptr<PagedScanOptions> scan;
	In(db.con, [&](ClientContext &context) { scan.reset(new PagedScanOptions(one->ScanOptions(context))); });
	for (auto &request : requests) {
		INFO(request.target);
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { one->Ask(context, request); }),
		           Is(string("jira: ") + ELSEWHERE));
		for (auto &reply : {writer->Read(request, NEVER), writer->Write(request, NEVER, false),
		                    writer->Write(request, NEVER, true)}) {
			CHECK(reply.kind == Reply::Kind::NOT_SENT);
			CHECK_THAT(reply.cause, Is(ELSEWHERE));
		}
		if (request.origin == one->Base().origin) { // the exchange sends no login to another one
			const auto out = http::Exchange(scan->parts, request, NEVER, scan->policy, scan->login.get()).Run().attempt;
			CHECK_FALSE(out.Answered());
			CHECK(out.sent == http::Sent::NO);
			CHECK_THAT(out.error, Is(ELSEWHERE));
		}
	}
	CHECK(db.Logged("\"path\"") == 0);
	// and what is the site's own goes out
	const auto out =
	    http::Exchange(scan->parts, one->Api().Myself(), NEVER, scan->policy, scan->login.get()).Run().attempt;
	CHECK(out.response.status == 200);
}

TEST_CASE("sites behind one gateway have pauses and streams of their own", "[login][pause]") {
	RobotDb db;
	RobotDb second(db.between);
	db.Robot("k", "another-token");
	const auto one = Get(db.con, "j"), same = Get(db.con, "k");
	second.NextIsSiteTwo();
	const auto two = Get(second.con, "j");
	REQUIRE(one->Base().origin == two->Base().origin);
	http::SharedGovernor *of_one = nullptr, *of_same = nullptr, *of_two = nullptr;
	In(db.con, [&](ClientContext &context) {
		of_one = &one->ScanOptions(context).parts.governor;
		of_same = &same->ScanOptions(context).parts.governor;
	});
	In(second.con, [&](ClientContext &context) { of_two = &two->ScanOptions(context).parts.governor; });
	CHECK(of_one == of_same); // one site, two logins: one limit
	CHECK(of_one != of_two);

	db.Faults(R"([{"path": "/rest/api/3/myself", "status": 429, "headers": {"Retry-After": "300"}}])");
	const auto start = std::chrono::steady_clock::now();
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { one->Me(context); }),
	           StartsWith("Jira 429 on GET /rest/api/3/myself: "));
	const string pause = "jira: the site asked for a pause, and ";
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { one->Me(context); }), StartsWith(pause));
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { same->ScanOptions(context); }), StartsWith(pause));
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteWriter writer(context, one); }), StartsWith(pause));
	In(second.con, [&](ClientContext &context) {
		CHECK(two->Me(context, true).account_id == "712020:b0000001");
		two->ScanOptions(context);
	});
	CHECK(WriterOf(second.con, two)->Read(two->Api().Myself(), NEVER).http_status == 200);
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
}

TEST_CASE("a change through the gateway", "[login][write]") {
	RobotDb db;
	const auto site = Get(db.con, "j");
	const auto writer = WriterOf(db.con, site);
	CHECK(writer->Read(site->Api().Myself(), NEVER).login == LoginVerdict::PROVEN);
	const auto created = writer->Write(CloudWriteApi(site->Base())->Create(NewIssue("By a robot")), NEVER, false);
	CHECK(created.http_status == 201);
	CHECK(created.login == LoginVerdict::PROVEN);
	CHECK(db.Logged("\"gateway\"") == 2);
}

TEST_CASE("a service account's secret that changes", "[login]") {
	RobotDb db;
	const auto attached = Get(db.con, "j");
	const auto ask = [&](ClientContext &context) {
		attached->Ask(context, attached->Api().Myself());
	};
	const auto present = [&](ClientContext &context) {
		PresentSite(context, *attached);
	};
	db.Robot("j", "new-token");
	CHECK_THAT(ErrorOf(db.con, ask),
	           Is("jira: secret 'j' was changed after this statement had read it. Run the statement again"));
	CHECK(ErrorOf(db.con, present) == "no error");

	const string other = "jira: secret 'j' is for another site, user or provider than when it was attached. DETACH and "
	                     "ATTACH again";
	// not even its cloud id is asked for
	db.Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	db.Robot("j", SERVICE, Env("JIRA_MOCK_URL2"));
	CHECK_THAT(ErrorOf(db.con, present), Is(other));
	db.Secret("j", "admin@example.com", "mock-token", db.between->Url());
	CHECK_THAT(ErrorOf(db.con, present), Is(other));
	for (const string provider : {"oauth_client_credentials", "oauth_authorization_code"}) {
		db.App("j", provider);
		CHECK_THAT(ErrorOf(db.con, present), Is(other));
		CHECK_THAT(ErrorOf(db.con, ask), ContainsSubstring("was changed after this statement had read it"));
	}
	CHECK(db.Logged("\"path\"") == 0);
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteOf(context, "j"); }),
	           Is("jira: secret 'j' has no login yet. Sign in: CALL jira_login('j')"));
}

TEST_CASE("a service account's token is in no text", "[login][secret]") {
	const string token = "very-secret-token";
	const string echo = "Bearer " + token;
	site::Site played({}, [&](site::Peer &peer) {
		site::Asked asked;
		while (peer.Next(asked)) {
			const bool tenant = asked.line.find(TENANT) != string::npos;
			peer.Answer(tenant ? 200 : 400, "Content-Type: application/json\r\n",
			            tenant ? string(R"({"cloudId": ")") + ONE + "\"}" : R"({"errorMessages": [")" + echo + "\"]}");
		}
	});
	RobotDb db;
	db.Do("CALL enable_logging('HTTP')");
	db.Robot("j", token, UrlOf(played));
	const auto site = Get(db.con, "j");
	auto request = site->Api().Myself();
	request.target += "/" + token;
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { site->Send(context, request); }),
	           Is("Jira 400 on GET /rest/api/3/myself/***: Bearer ***"));
	const auto reply = WriterOf(db.con, site)->Write(request, NEVER, false);
	CHECK(reply.http_status == 400);
	CHECK_THAT(reply.body, ContainsSubstring("Bearer ***") && !ContainsSubstring(token));
	CHECK_THAT(site->Redactor()(echo), Is("Bearer ***"));
	CHECK(db.One("SELECT count(*) > 1 FROM duckdb_logs WHERE type = 'HTTP' AND message LIKE '%/ex/jira/%'") == "true");
	CHECK(db.One("SELECT count(*) FROM duckdb_logs WHERE type = 'HTTP' AND message LIKE '%" + token + "%'") == "0");
}

TEST_CASE("requests about a login", "[login][http]") {
	RobotDb db;
	db.App("job", "oauth_client_credentials");
	db.Do("CALL enable_logging('HTTP')");
	const auto login = HttpOf(db.con, "job");
	const auto site = http::ParseUrl(db.between->Url()).origin;
	CHECK(login->Hosts().api == site);
	CHECK(login->Hosts().login == site);
	CHECK_THAT(login->Redactor()->Redact("mock-service-secret"), Is("***"));

	// without a login; any status comes back
	const auto tenant = login->Get(TenantInfoRequest(site), "", NEVER);
	CHECK(tenant.status == 200);
	CHECK_THAT(ParseTenantInfo(tenant.body), Is(ONE));
	CHECK(login->Get(GrantedSitesRequest(login->Hosts()), "", NEVER).status == 401);

	const auto api = CloudApi(GatewayOf(login->Hosts(), ONE));
	CHECK(login->Get(api->Myself(), "no-such-token", NEVER).status == 401);
	const auto me = login->Get(api->Myself(), SERVICE, NEVER);
	CHECK(me.status == 200);
	CHECK(me.Header("x-aaccountid") == "712020:b0000001");
	CHECK_THAT(login->Redactor()->Redact(string("Bearer ") + SERVICE), Is("Bearer ***"));

	// a token from the token endpoint, as 5L-b gets it
	datazoo::oauth2::ClientCredentialsGrant grant(login->Token(), AtlassianProvider(login->Hosts()),
	                                              {"mock-service-client", "mock-service-secret", "", nullptr});
	const auto token = grant.Fetch("", NEVER).tokens.access_token;
	CHECK(login->Get(api->Myself(), token, NEVER).status == 200);
	CHECK_THAT(login->Redactor()->Redact(token), Is("***"));

	CHECK(db.One("SELECT count(*) FROM duckdb_logs WHERE type = 'HTTP' AND message LIKE '%/oauth/token%' AND message "
	             "NOT LIKE '%/accessible-resources%'") == "1");
	CHECK(db.One("SELECT count(*) FROM duckdb_logs WHERE type = 'HTTP' AND (message LIKE '%mock-service%' OR message "
	             "LIKE '%" +
	             token + "%')") == "0");
}

TEST_CASE("a token goes to Atlassian's gateway only", "[login][http][address]") {
	RobotDb db;
	std::atomic<int> asked {0};
	site::Site other({}, [&](site::Peer &peer) {
		site::Asked request;
		while (peer.Next(request)) {
			asked++;
			peer.Answer(200, "", "{}");
		}
	});
	const auto login = HttpOf(db.con, "j");
	const auto mine = CloudApi(GatewayOf(login->Hosts(), ONE))->Myself();
	const auto refused = [&](const Request &request, const string &bearer) {
		try {
			login->Get(request, bearer, NEVER);
		} catch (std::exception &e) {
			return ErrorData(e).RawMessage();
		}
		return string("no error");
	};
	auto elsewhere = mine;
	elsewhere.origin = http::ParseUrl(UrlOf(other)).origin;
	CHECK_THAT(refused(elsewhere, SERVICE), Is(ELSEWHERE));
	CHECK_THAT(refused(elsewhere, ""), Is(ELSEWHERE));
	auto dots = mine;
	dots.target = string("/ex/jira/") + ONE + "/../" + TWO + MYSELF;
	CHECK_THAT(refused(dots, SERVICE), Is(ELSEWHERE));
	CHECK(asked == 0);
	CHECK(db.Logged("\"path\"") == 0);

	// at a real site the gateway is another host than the site: a token is not for that one
	db.Robot("real", SERVICE, "https://jira.invalid");
	const auto real = HttpOf(db.con, "real");
	CHECK_THAT(real->Hosts().api.Base(), Is("https://api.atlassian.com"));
	CHECK_THAT(real->Hosts().login.Base(), Is("https://auth.atlassian.com"));
	for (const string host : {"https://jira.invalid", "https://auth.atlassian.com", "http://api.atlassian.com"}) {
		try {
			real->Get(Request::Make("GET", {http::ParseUrl(host).origin, MYSELF}), SERVICE, NEVER);
			FAIL("sent to " << host);
		} catch (std::exception &e) {
			CHECK_THAT(ErrorData(e).RawMessage(), Is(ELSEWHERE));
		}
	}
}

TEST_CASE("the login's own requests have the rules of the site's", "[login][http][pause]") {
	RobotDb db;
	db.App("job", "oauth_client_credentials");
	db.App("job2", "oauth_client_credentials", "another-client");
	const auto login = HttpOf(db.con, "job");
	const auto site = http::ParseUrl(db.between->Url()).origin;
	const auto error = [&](const std::shared_ptr<LoginHttp> &from, const Request &request,
	                       const http::Canceller &canceller) {
		try {
			from->Get(request, "", canceller);
		} catch (std::exception &e) {
			return ErrorData(e).RawMessage();
		}
		return string("no error");
	};
	SECTION("a governor for each client at the token endpoint") {
		const auto job2 = HttpOf(db.con, "job2"), again = HttpOf(db.con, "job");
		CHECK(&login->Token().parts.governor == &again->Token().parts.governor);
		CHECK(&login->Token().parts.governor != &job2->Token().parts.governor);
		const auto j = Get(db.con, "j");
		In(db.con, [&](ClientContext &context) {
			CHECK(&login->Token().parts.governor != &j->ScanOptions(context).parts.governor);
		});
	}
	SECTION("a pause of the site holds up neither the gateway nor the token endpoint") {
		db.Faults(R"([{"path": "/_edge/tenant_info", "status": 429, "headers": {"Retry-After": "300"}}])");
		CHECK(login->Get(TenantInfoRequest(site), "", NEVER).status == 429);
		CHECK_THAT(error(login, TenantInfoRequest(site), NEVER), StartsWith("the site asked for a pause, and "));
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteOf(context, "j"); }),
		           StartsWith("jira: cannot find the Atlassian site behind " + HostOf(site) +
		                      ": the site asked for a pause, and ") &&
		               EndsWith(". Check SITE of secret 'j'"));
		CHECK(login->Get(CloudApi(GatewayOf(login->Hosts(), ONE))->Myself(), SERVICE, NEVER).status == 200);
		datazoo::oauth2::ClientCredentialsGrant grant(login->Token(), AtlassianProvider(login->Hosts()),
		                                              {"mock-service-client", "mock-service-secret", "", nullptr});
		CHECK_FALSE(grant.Fetch("", NEVER).tokens.access_token.empty());
	}
	SECTION("no answer") {
		db.Do("SET jira_max_retries = 1");
		db.Robot("closed", SERVICE, "http://127.0.0.1:1");
		const auto closed = HttpOf(db.con, "closed");
		CHECK_THAT(error(closed, TenantInfoRequest(http::ParseUrl("http://127.0.0.1:1").origin), NEVER),
		           Is("no answer to GET /_edge/tenant_info after 2 attempts: cannot connect to 127.0.0.1:1"));
	}
	SECTION("a cancel") {
		http::Canceller stopped;
		stopped.stopped = [] {
			return true;
		};
		CHECK_THROWS_AS(login->Get(TenantInfoRequest(site), "", stopped), InterruptException);
		CHECK(db.Asked(TENANT) == 0);
	}
	SECTION("external access") {
		db.Do("SET enable_external_access = false");
		const string off = "Jira cannot be reached: enable_external_access is false in this session";
		CHECK_THAT(
		    ErrorOf(db.con, [&](ClientContext &context) { LoginHttp::Open(context, ReadSecret(context, "job")); }),
		    Is(off));
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteOf(context, "j"); }), Is(off));
		CHECK(db.Asked(TENANT) == 0);
	}
}

TEST_CASE("an interrupt ends the question for the cloud id", "[login][http]") {
	RobotDb db;
	db.Faults(R"([{"path": "/_edge/tenant_info", "delay_ms": 5000}])");
	const auto start = std::chrono::steady_clock::now();
	std::thread interrupt([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		db.con.Interrupt();
	});
	const auto result = db.con.Query("FROM jira_ping('j')");
	interrupt.join();
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
}
