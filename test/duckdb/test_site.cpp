// What jira_site.hpp promises, where SQL cannot look yet. Against the mock: test/duckdb/run.sh.
#include "jira_extension.hpp"
#include "jira_register.hpp"
#include "jira_site.hpp"

#include "datazoo/http/exchange.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <cstdlib>
#include <functional>
#include <thread>

namespace duckdb {
// jira_extension.cpp is not here (CMakeLists.txt)
void JiraExtension::Load(ExtensionLoader &) {
}
string JiraExtension::Name() {
	return "jira";
}
string JiraExtension::Version() const {
	return "0.0.0";
}
//! As jira_extension.cpp has it, but only the tables whose rows come out of issues.
const duckdb::vector<jira::TableSpec> &jira::FixedTables() {
	static const duckdb::vector<jira::TableSpec> tables = [] {
		duckdb::vector<jira::TableSpec> out;
		jira::AddCommentTables(out);
		jira::AddChangelogTable(out);
		jira::AddLinkTable(out);
		return out;
	}();
	return tables;
}

} // namespace duckdb

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;
namespace http = datazoo::http;

namespace {

//! DuckDB has an Equals too.
auto Is(const string &text) {
	return Catch::Matchers::Equals(text);
}

string Env(const char *name) {
	const auto value = std::getenv(name);
	return value ? value : "";
}

struct Db {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	Db() : db(nullptr, Config()), con(db) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterPing(loader);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SELECT jira_mock('POST', '/__mock/reset')");
	}
	void Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
	}
	string One(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		for (auto &row : *result) {
			return row.template GetValue<string>(0);
		}
		return "no row";
	}
	void Secret(const string &name, const string &email = "admin@example.com", const string &token = "mock-token",
	            const string &site = Env("JIRA_MOCK_URL")) {
		Do("CREATE OR REPLACE SECRET " + name + " (TYPE jira, SITE '" + site + "', EMAIL '" + email + "', API_TOKEN '" +
		   token + "')");
	}
	void Faults(const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/faults', '" + json + "')");
	}
	//! How many requests the mock got for this path.
	int Asked(const string &path) {
		const auto log = One("SELECT jira_mock('GET', '/__mock/requests')");
		int n = 0;
		for (auto at = log.find("\"" + path + "\""); at != string::npos; at = log.find("\"" + path + "\"", at + 1)) {
			n++;
		}
		return n;
	}
};

//! As a table function would: inside a transaction of this connection.
void In(Connection &con, const std::function<void(ClientContext &)> &what) {
	con.context->RunFunctionInTransaction([&] { what(*con.context); });
}

string ErrorOf(Connection &con, const std::function<void(ClientContext &)> &what) {
	try {
		In(con, what);
	} catch (std::exception &e) {
		return ErrorData(e).RawMessage();
	}
	return "no error";
}

shared_ptr<Site> Get(Connection &con, const string &secret) {
	shared_ptr<Site> site;
	In(con, [&](ClientContext &context) { site = SiteOf(context, secret); });
	return site;
}

Request EmptySearch(const Site &site) {
	SearchRequest search;
	search.jql = "project = NOSUCH";
	return site.Api().Search(search);
}

constexpr const char *MYSELF = "/rest/api/3/myself";

} // namespace

TEST_CASE("the user is asked for once per login, not per Site", "[site]") {
	Db db;
	db.Secret("a");
	db.Secret("b");
	db.Secret("c", "agent@example.com", "agent-token");
	In(db.con, [&](ClientContext &context) {
		CHECK(SiteOf(context, "a")->Me(context).account_id == "712020:a0000001");
		CHECK(SiteOf(context, "a")->Me(context).time_zone == "Europe/Berlin");
		CHECK(SiteOf(context, "b")->Me(context).account_id == "712020:a0000001");
	});
	CHECK(db.Asked(MYSELF) == 1);
	In(db.con, [&](ClientContext &context) {
		CHECK(SiteOf(context, "c")->Me(context).account_id == "712020:a0000002");
		CHECK(SiteOf(context, "a")->Me(context, true).account_id == "712020:a0000001");
	});
	CHECK(db.Asked(MYSELF) == 3);
	db.Do("SET jira_metadata_ttl = 0");
	In(db.con, [&](ClientContext &context) { SiteOf(context, "a")->Me(context); });
	CHECK(db.Asked(MYSELF) == 4);
}

TEST_CASE("what is remembered belongs to the login, the name to the Site", "[site]") {
	Db db;
	db.Secret("a");
	db.Secret("b");
	db.Secret("c", "admin@example.com", "another");
	const auto a = Get(db.con, "a"), b = Get(db.con, "b"), c = Get(db.con, "c");
	CHECK(&a->Names() == &b->Names());
	CHECK(&a->Columns() == &b->Columns());
	CHECK(&a->Names() != &c->Names());
	CHECK(b->Login().secret_name == "b");
	// it outlives the Sites, but not into another instance
	const auto names = &a->Names();
	CHECK(&Get(db.con, "a")->Names() == names);
	Db other;
	other.Secret("a");
	CHECK(&Get(other.con, "a")->Names() != names);
}

TEST_CASE("an empty answer is proven by the user it names", "[site]") {
	Db db;
	db.Secret("j");
	const auto site = Get(db.con, "j");
	Response empty;
	In(db.con, [&](ClientContext &context) { empty = site->Send(context, EmptySearch(*site)); });
	CHECK_FALSE(site->Proven(empty)); // /myself was not asked yet
	CHECK_FALSE(site->Proven(Response {200, {}, "{}"}));
	In(db.con, [&](ClientContext &context) { site->Me(context); });
	CHECK(site->Proven(empty));
	CHECK_FALSE(site->Proven(Response {200, {}, "{}"}));
	CHECK_FALSE(site->Proven(Response {200, {{"x-aaccountid", ""}}, "{}"}));
	CHECK_FALSE(site->Proven(Response {200, {{"x-aaccountid", "712020:a0000002"}}, "{}"}));
	CHECK(db.Asked(MYSELF) == 1);
	In(db.con, [&](ClientContext &context) { site->ProveLogin(context); }); // a proxy may remove the header
	In(db.con, [&](ClientContext &context) { site->ProveLogin(context, "712020:a0000001"); });
	CHECK(db.Asked(MYSELF) == 3);
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { site->ProveLogin(context, "712020:a0000002"); }),
	           Is("Jira answered as another user than the one of secret 'j'. Run the statement again, and check that "
	              "no proxy keeps answers for others"));
}

TEST_CASE("a token that is revoked between two requests is noticed", "[site]") {
	Db db;
	db.Secret("j");
	const auto site = Get(db.con, "j");
	In(db.con, [&](ClientContext &context) { site->Me(context); });
	db.Faults(R"([{"path": "/rest/api/3/search/jql", "revoke": true}])");
	Response empty;
	const auto error = ErrorOf(db.con, [&](ClientContext &context) { site->Send(context, EmptySearch(*site)); });
	CHECK_THAT(error, Is("Jira answered as if nobody had logged in. The site rejected the login of secret 'j'. Check "
	                     "its EMAIL and API_TOKEN; a token can be expired or revoked"));
	// without that header, as measured on a real site: 200, no issues, nobody named
	In(db.con, [&](ClientContext &context) { empty = site->Ask(context, EmptySearch(*site)); });
	CHECK(empty.status == 200);
	CHECK_FALSE(site->Proven(empty));
	CHECK_THAT(
	    ErrorOf(db.con, [&](ClientContext &context) { site->ProveLogin(context); }),
	    Is("Jira 401 on GET /rest/api/3/myself: Client must be authenticated to access this resource. The site "
		   "rejected the login of secret 'j'. Check its EMAIL and API_TOKEN; a token can be expired or revoked"));
}

TEST_CASE("a changed secret does not keep the old login", "[site]") {
	Db db;
	db.Secret("j");
	const auto attached = Get(db.con, "j");
	db.Secret("j", "admin@example.com", "new");
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { attached->Ask(context, attached->Api().Myself()); }),
	           Is("jira: secret 'j' was changed after this statement had read it. Run the statement again"));
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { attached->ScanOptions(context); }),
	           ContainsSubstring("was changed"));
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { attached->ProveLogin(context); }),
	           ContainsSubstring("was changed"));
	In(db.con, [&](ClientContext &context) {
		const auto now = PresentSite(context, *attached);
		CHECK(now->Login().token == "new");
		CHECK(now->Ask(context, now->Api().Myself()).status == 401);
	});
	CHECK(db.Asked(MYSELF) == 1);

	const string other = "jira: secret 'j' is for another site, user or provider than when it was attached. DETACH and "
	                     "ATTACH again";
	const auto present = [&](ClientContext &context) {
		PresentSite(context, *attached);
	};
	db.Secret("j", "agent@example.com", "agent-token");
	CHECK_THAT(ErrorOf(db.con, present), Is(other));
	db.Secret("j", "admin@example.com", "mock-token", Env("JIRA_MOCK_URL2"));
	CHECK_THAT(ErrorOf(db.con, present), Is(other));
	db.Do("DROP SECRET j");
	CHECK_THAT(ErrorOf(db.con, present), Is("jira: no secret named 'j' of TYPE jira"));
	db.Secret("j"); // as it was
	CHECK(ErrorOf(db.con, present) == "no error");
}

TEST_CASE("the secret of a site is found by its host", "[secret]") {
	Db db;
	const auto find = [&](const string &path) {
		string name;
		const auto error = ErrorOf(db.con, [&](ClientContext &context) { name = FindSecret(context, path); });
		return name.empty() ? error : name;
	};
	CHECK_THAT(find("acme.atlassian.net"),
	           Is("no Jira secret for acme.atlassian.net. Create one: CREATE SECRET (TYPE jira, SITE "
	              "'acme.atlassian.net', EMAIL '...', API_TOKEN '...')"));
	db.Secret("a", "bot@example.com", "x", "acme");
	db.Secret("b", "bot@example.com", "x", "your-domain");
	db.Secret("c", "bot@example.com", "x", "jira.example.com:8443");
	for (auto path : {"acme", "acme.atlassian.net", "ACME.atlassian.net", "https://acme.atlassian.net/"}) {
		CHECK(find(path) == "a");
	}
	CHECK(find("your-domain.atlassian.net") == "b");
	CHECK(find("jira.example.com:8443") == "c");
	CHECK_THAT(find("jira.example.com"), ContainsSubstring("no Jira secret for jira.example.com."));
	CHECK_THAT(find("acme.atlassian.net.evil.example.com"), ContainsSubstring("no Jira secret for"));
	CHECK_THAT(find("https://bot:hunter2@acme.atlassian.net"),
	           Is("ATTACH needs the address of a Jira site and nothing else, for example ATTACH 'acme.atlassian.net' "
	              "AS j (TYPE jira)"));

	db.Secret("\"a 2\"", "other@example.com", "x", "acme");
	CHECK_THAT(find("acme"), Is("several Jira secrets for acme.atlassian.net: a, a 2. Name one: ATTACH 'acme' AS j "
	                            "(TYPE jira, SECRET a)"));
	// a narrower scope wins; one for something else does not count
	db.Do("CREATE OR REPLACE SECRET \"a 2\" (TYPE jira, SITE 'acme', EMAIL 'o@example.com', API_TOKEN 'x', SCOPE "
	      "'acme')");
	CHECK(find("acme") == "a");
	db.Do("CREATE OR REPLACE SECRET \"a 2\" (TYPE jira, SITE 'acme', EMAIL 'o@example.com', API_TOKEN 'x', SCOPE "
	      "'else')");
	CHECK(find("acme") == "a");
	// the scope never sends a login to another site
	db.Do("CREATE SECRET wide (TYPE jira, SITE 'other', EMAIL 'o@example.com', API_TOKEN 'x', SCOPE "
	      "'acme.atlassian.net')");
	CHECK(find("acme") == "a");
}

TEST_CASE("nothing is sent without external access, or to another address", "[site]") {
	Db db;
	db.Secret("j");
	const auto site = Get(db.con, "j");
	auto elsewhere = site->Api().Myself();
	elsewhere.origin = http::ParseUrl("https://evil.example.com").origin;
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { site->Send(context, elsewhere); }),
	           Is("jira: a request to another address than the site's"));
	db.Do("SET enable_external_access = false");
	const string off = "Jira cannot be reached: enable_external_access is false in this session";
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { site->Me(context); }), Is(off));
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { site->ScanOptions(context); }), Is(off));
	CHECK(db.Asked(MYSELF) == 0);
}

TEST_CASE("a scan's parts outlive the query, the catalog and the database", "[site]") {
	std::unique_ptr<PagedScanOptions> options;
	Request request;
	{
		Db db;
		db.Secret("a");
		db.Secret("b", "agent@example.com", "agent-token");
		db.Do("SET jira_max_streams = 3");
		In(db.con, [&](ClientContext &context) {
			const auto a = SiteOf(context, "a"), b = SiteOf(context, "b");
			options.reset(new PagedScanOptions(a->ScanOptions(context)));
			request = a->Api().Myself();
			// one site, two logins: one limit and one pause
			CHECK(&options->parts.governor == &b->ScanOptions(context).parts.governor);
		});
		CHECK(options->streams == 3);
		CHECK(options->login->For() == request.origin);
		CHECK(options->redactor->Redact("mock-token") == "***");
	}
	const auto out =
	    http::Exchange(options->parts, request, http::Canceller(), options->policy, options->login.get()).Run();
	CHECK(out.attempt.response.status == 200);
}

TEST_CASE("many threads", "[site]") {
	Db db;
	db.Secret("j");
	std::atomic<int> wrong {0};
	std::vector<std::thread> threads;
	const auto shared = Get(db.con, "j");
	for (int t = 0; t < 8; t++) {
		threads.emplace_back([&, t] {
			Connection con(db.db);
			for (int i = 0; i < 10; i++) {
				const auto error = ErrorOf(con, [&](ClientContext &context) {
					const auto site = t % 2 ? shared : SiteOf(context, "j");
					const auto me = site->Me(context, i % 3 == 0);
					site->ScanOptions(context);
					if (me.account_id != "712020:a0000001" ||
					    !site->Proven({200, {{"x-aaccountid", me.account_id}}, ""})) {
						wrong++;
					}
				});
				wrong += error != "no error";
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(wrong == 0);
}

// Last, and at the mock's other name: the pause stays with the address for the rest of the process.
TEST_CASE("an interrupt ends a pause of 90 seconds", "[site][pause]") {
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", Env("JIRA_MOCK_URL2"));
	db.Faults(R"([{"path": "/rest/", "status": 429, "headers": {"Retry-After": "90"}}])");
	const auto start = std::chrono::steady_clock::now();
	std::thread interrupt([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(1000));
		db.con.Interrupt();
	});
	const auto result = db.con.Query("FROM jira_ping('j')");
	interrupt.join();
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
	CHECK(took.count() > 0.9);
	CHECK(took.count() < 3);
	CHECK(db.Asked(MYSELF) == 1);

	// a scan that may not wait that long does not start
	db.Do("SET jira_max_retry_wait = 60");
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteOf(context, "j")->ScanOptions(context); }),
	           ContainsSubstring("jira_max_retry_wait allows 60. Try again later, or SET jira_max_retry_wait = "));
}
