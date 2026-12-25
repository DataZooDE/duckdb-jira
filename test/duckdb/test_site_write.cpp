// What jira_site_write.hpp promises: the requests of a COMMIT, sent while DuckDB commits, and what is known of each
// when its answer is missing, refused or from somebody else. Against the mock (run.sh), and against sites that a test
// plays byte by byte.
#include "between.hpp"
#include "jira_catalog.hpp"
#include "jira_site_write.hpp"
#include "jira_write_api.hpp"
#include "site_db.hpp"

#include "../../datazoo-http/test/transport/site.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"
#include "duckdb_compat.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <thread>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;
using std::chrono::milliseconds;
using Kind = Reply::Kind;

namespace {

constexpr const char *BULK = "/rest/api/3/issue/bulk";
constexpr const char *ME = "712020:a0000001"; // admin@example.com
constexpr const char *MY_HEADER = "X-AACCOUNTID: 712020:a0000001\r\n";
constexpr const char *JSON_TYPE = "Content-Type: application/json;charset=UTF-8\r\n";

const http::Canceller NEVER;

string NewIssue(const string &summary) {
	return R"({"issueUpdates": [{"fields": {"project": {"key": "DEV"}, "issuetype": {"name": "Task"}, "summary": ")" +
	       summary + R"("}}]})";
}

Request Create(const Site &site, const string &summary = "Pump leaks") {
	return CloudWriteApi(site.Login().origin)->Create(NewIssue(summary));
}

std::unique_ptr<SiteWriter> WriterOf(Connection &con, const shared_ptr<Site> &site) {
	std::unique_ptr<SiteWriter> writer;
	In(con, [&](ClientContext &context) { writer.reset(new SiteWriter(context, site)); });
	return writer;
}

struct Timer {
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	double Seconds() const {
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	}
};

//! A canceller that says stop after so long.
http::Canceller After(milliseconds time) {
	const auto end = std::chrono::steady_clock::now() + time;
	http::Canceller canceller;
	canceller.stopped = [end] {
		return std::chrono::steady_clock::now() >= end;
	};
	return canceller;
}

//! A DuckDB with a secret j for the mock, over an address of its own: what one test throttles slows down no other.
struct MockDb : Db {
	Between between {Env("JIRA_MOCK_URL")};
	MockDb() {
		Secret("j", "admin@example.com", "mock-token", between.Url());
	}
	int Issues(const string &summary) {
		const auto site = Get(con, "j");
		SearchRequest search;
		search.jql = "project = DEV ORDER BY id";
		search.fields = {"summary"};
		string body;
		In(con, [&](ClientContext &context) { body = site->Send(context, site->Api().Search(search)).body; });
		int n = 0;
		for (auto at = body.find("\"" + summary + "\""); at != string::npos;
		     at = body.find("\"" + summary + "\"", at + 1)) {
			n++;
		}
		return n;
	}
};

//! A site that answers every request the same way.
struct Played {
	explicit Played(const string &headers_p, const string &body_p, int status_p = 200, site::Options options = {})
	    : headers(headers_p), body(body_p), status(status_p), server(options, [this](site::Peer &peer) {
		      site::Asked asked;
		      while (peer.Next(asked)) {
			      peer.Answer(status, headers, body);
		      }
	      }) {
	}
	string headers, body;
	std::atomic<int> status;
	site::Site server;
};

string UrlOf(const site::Site &site) {
	auto url = site.Url();
	url.pop_back();
	return url;
}

// ---- a Jira catalog whose COMMIT does what the test says
std::function<void(ClientContext &)> on_commit;

class ProbeManager : public TransactionManager {
public:
	explicit ProbeManager(AttachedDatabase &db) : TransactionManager(db) {
	}
	Transaction &StartTransaction(ClientContext &context) override {
		std::lock_guard<std::mutex> guard(lock);
		transactions.push_back(make_uniq<Transaction>(*this, context));
		return *transactions.back();
	}
	ErrorData CommitTransaction(ClientContext &context, Transaction &) override {
		if (on_commit) {
			on_commit(context);
		}
		return ErrorData();
	}
	void RollbackTransaction(Transaction &) override {
	}
	void Checkpoint(ClientContext &, bool) override {
	}

private:
	std::mutex lock;
	duckdb::vector<unique_ptr<Transaction>> transactions; // until the database is closed
};

struct CommitDb : MockDb {
	shared_ptr<Site> staged;

	CommitDb() {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		StorageExtension::Find(DBConfig::GetConfig(*db.instance), "jira")->create_transaction_manager =
		    [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &attached,
			   Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<ProbeManager>(attached);
		};
		Do("ATTACH '" + between.Url() + "' AS jw (TYPE jira, SECRET j)");
	}
	~CommitDb() {
		on_commit = nullptr;
	}
	//! What a statement on the catalog does: its transaction takes part, and the login is read.
	void Stage() {
		In(con, [&](ClientContext &context) {
			staged = AttachedAs(context, "jw").site;
			auto &catalog = Catalog::GetCatalog(context, duckdb_compat::Ident("jw"));
			MetaTransaction::Get(context).GetTransaction(catalog.GetAttached());
		});
	}
};

} // namespace

TEST_CASE("a change is sent while DuckDB commits, also after its secret is gone", "[write][commit]") {
	CommitDb db;
	db.Do("CALL enable_logging('HTTP')");
	db.Do("BEGIN");
	db.Stage();
	const string secret = GENERATE("DROP SECRET j",
	                               "CREATE OR REPLACE SECRET j (TYPE jira, SITE 'https://other.example.com', EMAIL "
	                               "'b@example.com', API_TOKEN 'other-token')",
	                               "SELECT 1");
	db.Do(secret);
	Reply me, created;
	bool active = true;
	string error;
	on_commit = [&](ClientContext &context) {
		active = context.transaction.HasActiveTransaction();
		try {
			SiteWriter writer(context, db.staged);
			const http::QueryCanceller canceller(context);
			me = writer.Read(db.staged->Api().Myself(), canceller.Get());
			created = writer.Write(Create(*db.staged, "Sent by COMMIT"), canceller.Get(), false);
		} catch (std::exception &e) {
			error = ErrorData(e).RawMessage();
		}
	};
	db.Do("COMMIT");
	CHECK(error == "");
	CHECK_FALSE(active);
	CHECK(me.kind == Kind::ANSWERED);
	CHECK(me.login == LoginVerdict::PROVEN);
	CHECK(created.kind == Kind::ANSWERED);
	CHECK(created.http_status == 201);
	CHECK(created.json);
	CHECK(created.login == LoginVerdict::PROVEN);
	CHECK(created.cause == "");
	CHECK(created.retry_after == -1);
	CHECK_FALSE(created.cancelled);
	CHECK(db.Asked(BULK) == 1);
	db.Secret("j", "admin@example.com", "mock-token", db.between.Url());
	CHECK(db.Issues("Sent by COMMIT") == 1);
	CHECK(db.One("SELECT count(*) FROM duckdb_logs WHERE message LIKE '%/issue/bulk%201%'") == "1");
	CHECK(db.One("SELECT count(*) FROM duckdb_logs WHERE message LIKE '%mock-token%' AND type = 'HTTP'") == "0");
}

TEST_CASE("an interrupted COMMIT", "[write][commit]") {
	CommitDb db;
	db.Do("BEGIN");
	db.Stage();
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "delay_ms": 700}])");
	Reply out, next;
	string error;
	on_commit = [&](ClientContext &context) {
		try {
			SiteWriter writer(context, db.staged);
			const http::QueryCanceller canceller(context);
			std::thread interrupt([&] {
				std::this_thread::sleep_for(milliseconds(250));
				db.con.Interrupt();
			});
			out = writer.Write(Create(*db.staged, "Out before the interrupt"), canceller.Get(), false);
			interrupt.join();
			next = writer.Write(Create(*db.staged, "After it"), canceller.Get(), false);
		} catch (std::exception &e) {
			error = ErrorData(e).RawMessage();
		}
	};
	db.con.Query("COMMIT"); // DuckDB may say that it was interrupted
	CHECK(error == "");
	CHECK(out.kind == Kind::ANSWERED);
	CHECK(out.http_status == 201);
	CHECK(next.kind == Kind::NOT_SENT);
	CHECK(next.cancelled);
	CHECK(db.Asked(BULK) == 1);
}

TEST_CASE("nothing is sent without external access", "[write][commit]") {
	CommitDb db;
	db.Do("BEGIN");
	db.Stage();
	const auto asked = db.Asked(MYSELF);
	db.Do("SET enable_external_access = false");
	string error;
	on_commit = [&](ClientContext &context) {
		try {
			SiteWriter writer(context, db.staged);
			writer.Write(Create(*db.staged), NEVER, false);
		} catch (std::exception &e) {
			error = ErrorData(e).RawMessage();
		}
	};
	db.Do("COMMIT");
	CHECK_THAT(error, Is("Jira cannot be reached: enable_external_access is false in this session"));
	CHECK(db.Asked(BULK) == 0);
	CHECK(db.Asked(MYSELF) == asked);
}

TEST_CASE("the CA file and the settings are read once, before the first request", "[write]") {
	const site::Authority authority("test authority");
	const auto pem = authority.Issue("site", "DNS:localhost");
	site::Options secure;
	secure.tls = &pem;
	Played played(string(JSON_TYPE) + MY_HEADER, "{}", 429, secure);
	const auto file = Env("TMPDIR").empty() ? string("jira_ca.pem") : Env("TMPDIR") + "/jira_ca.pem";
	std::ofstream(file) << authority.Cert();
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(played.server));
	const auto site = Get(db.con, "j");

	db.Do("SET jira_ca_cert_file = '/no/such/file.pem'");
	CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteWriter writer(context, site); }),
	           StartsWith("jira: cannot read jira_ca_cert_file '/no/such/file.pem': "));
	CHECK(played.server.connections == 0);

	db.Do("SET jira_ca_cert_file = '" + file + "'");
	db.Do("SET jira_max_retries = 0");
	const auto writer = WriterOf(db.con, site);
	std::remove(file.c_str());
	db.Do("SET jira_ca_cert_file = '/no/such/file.pem'");
	db.Do("SET jira_max_retries = 5");
	CHECK(writer->Write(Create(*site), NEVER, false).http_status == 429);
	CHECK(played.server.requests == 1);
	played.status = 200;
	CHECK(writer->Read(site->Api().Myself(), NEVER).http_status == 200);
	CHECK(played.server.requests == 2);
}

TEST_CASE("a change that could not be sent", "[write]") {
	Db db;
	db.Do("SET jira_max_retries = 1");
	SECTION("nobody listens") {
		string url;
		{
			const site::Site closed({}, [](site::Peer &) {});
			url = UrlOf(closed);
		}
		db.Secret("j", "admin@example.com", "mock-token", url);
		const auto site = Get(db.con, "j");
		const auto writer = WriterOf(db.con, site);
		for (const bool look_again : {false, true}) {
			const auto reply = writer->Write(Create(*site), NEVER, look_again);
			CHECK(reply.kind == Kind::NOT_SENT);
			CHECK_THAT(reply.cause, Is("cannot connect to " + url.substr(7)));
			CHECK_FALSE(reply.cancelled);
			CHECK(reply.http_status == 0);
		}
		CHECK(writer->Read(site->Api().Myself(), NEVER).kind == Kind::NOT_SENT);
	}
	SECTION("the certificate is not trusted") {
		const site::Authority authority("test authority");
		const auto pem = authority.Issue("site", "DNS:localhost");
		site::Options secure;
		secure.tls = &pem;
		Played played(MY_HEADER, "{}", 200, secure);
		db.Secret("j", "admin@example.com", "mock-token", UrlOf(played.server));
		const auto site = Get(db.con, "j");
		const auto reply = WriterOf(db.con, site)->Write(Create(*site), NEVER, false);
		CHECK(reply.kind == Kind::NOT_SENT);
		CHECK_THAT(reply.cause, EndsWith(". If the site or a proxy uses a certificate authority of your own, name its "
		                                 "file in jira_ca_cert_file"));
		CHECK(played.server.requests == 0);
	}
	SECTION("it is for another address") {
		Played played(MY_HEADER, "{}"), other(MY_HEADER, "{}");
		db.Secret("j", "admin@example.com", "mock-token", UrlOf(played.server));
		const auto site = Get(db.con, "j");
		auto request = Create(*site);
		request.origin = http::ParseUrl(UrlOf(other.server)).origin;
		const auto reply = WriterOf(db.con, site)->Write(request, NEVER, false);
		CHECK(reply.kind == Kind::NOT_SENT);
		CHECK_THAT(reply.cause, Is("a request to another address than the site's"));
		request.origin = site->Login().origin;
		request.target = "/rest/api/3/issue/1 HTTP/1.1";
		CHECK(WriterOf(db.con, site)->Write(request, NEVER, false).kind == Kind::NOT_SENT);
		CHECK(played.server.connections == 0);
		CHECK(other.server.connections == 0);
	}
}

TEST_CASE("a change whose answer is lost is sent once", "[write][lost]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	const auto api = CloudWriteApi(site->Login().origin);
	const auto writer = WriterOf(db.con, site);
	const bool look_again = GENERATE(false, true);
	const string when = GENERATE("before", "after");
	const bool done = when == "after";
	INFO(when);
	const auto lost = [&](const Request &request, const string &method) {
		db.Faults(R"([{"path": "/rest/api/3/issue", "method": ")" + method + R"(", "drop": ")" + when + "\"}]");
		db.Do("SELECT jira_mock('DELETE', '/__mock/requests')");
		const auto reply = writer->Write(request, NEVER, look_again);
		CHECK(reply.kind == Kind::LOST);
		CHECK_FALSE(reply.cancelled);
		CHECK(reply.http_status == 0);
		CHECK(reply.body == "");
		CHECK_THAT(reply.cause, Is("the answer of 127.0.0.1 ends in the middle"));
		CHECK(reply.login == LoginVerdict::NOT_KNOWN);
		CHECK(db.Asked(request.target.substr(0, request.target.find('?'))) == 1);
	};
	auto create = Create(*site, "Lost on the way");
	SECTION("as the API marks it") {
	}
	SECTION("however it is marked") {
		create.repeat = GENERATE(http::Repeat::SAFE, http::Repeat::IDEMPOTENT);
		create.leave_when_stopped = true;
	}
	lost(create, "POST");
	CHECK(db.Issues("Lost on the way") == (done ? 1 : 0));
	lost(api->Edit("DEV-20", R"({"fields": {"summary": "Edited"}})", false), "PUT");
	CHECK(db.Issues("Edited") == (done ? 1 : 0));
	lost(api->Delete("DEV-20"), "DELETE");
	const auto issue = writer->Read(site->Api().Fetch({"DEV-20"}, {"summary"}), NEVER);
	CHECK((issue.body.find("\"summary\"") == string::npos) == done);
}

TEST_CASE("an answer that breaks off, or never begins", "[write][lost]") {
	const string answer =
	    GENERATE("", "HTTP/1.1 201 Created\r\nX-AACCOUNTID: 712020:a0000001\r\nContent-Length: 50\r\n\r\n{");
	site::Site broken({}, [&](site::Peer &peer) {
		site::Asked asked;
		peer.Next(asked);
		peer.Write(answer);
	});
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(broken));
	const auto site = Get(db.con, "j");
	const auto reply = WriterOf(db.con, site)->Write(Create(*site), NEVER, false);
	CHECK(reply.kind == Kind::LOST);
	CHECK(reply.http_status == 0);
	CHECK_THAT(reply.cause, Is(answer.empty() ? "localhost closed the connection before it answered"
	                                          : "the answer of localhost ends in the middle"));
	CHECK(broken.requests == 1);
	CHECK(broken.connections == 1);
}

TEST_CASE("a gateway's error is an answer, and the change is not sent again", "[write][lost]") {
	const int status = GENERATE(500, 502, 503, 504, 408);
	Played gateway("Content-Type: text/html\r\n", "<html>Bad gateway</html>", status);
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(gateway.server));
	const auto site = Get(db.con, "j");
	const auto reply = WriterOf(db.con, site)->Write(Create(*site), NEVER, false);
	CHECK(reply.kind == Kind::ANSWERED);
	CHECK(reply.http_status == status);
	CHECK_FALSE(reply.json);
	CHECK(reply.login == LoginVerdict::NOT_KNOWN);
	CHECK(gateway.server.requests == 1);
}

TEST_CASE("a read is repeated, until its deadline", "[write]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	const auto writer = WriterOf(db.con, site);
	db.Faults(R"([{"path": "/rest/api/3/myself", "drop": "after"}])");
	const auto me = writer->Read(site->Api().Myself(), NEVER);
	CHECK(me.kind == Kind::ANSWERED);
	CHECK(me.http_status == 200);
	CHECK(db.Asked(MYSELF) == 2);

	// settling has 30 s in all
	db.Faults(R"([{"path": "/rest/api/3/myself", "delay_ms": 3000}])");
	const Timer timer;
	http::Canceller canceller;
	canceller.deadline = std::chrono::steady_clock::now() + milliseconds(300);
	const auto late = writer->Read(site->Api().Myself(), canceller);
	CHECK(late.kind == Kind::LOST);
	CHECK_FALSE(late.cancelled);
	CHECK_THAT(late.cause, Is("no answer in time"));
	CHECK(timer.Seconds() < 2);
	// a read is not waited for
	const auto stopped = writer->Read(site->Api().Myself(), After(milliseconds(0)));
	CHECK(stopped.kind == Kind::NOT_SENT);
	CHECK(stopped.cancelled);
}

TEST_CASE("who was asked", "[write][login]") {
	struct Case {
		int status;
		string headers;
		LoginVerdict login;
	};
	const string failed = "X-Seraph-LoginReason: AUTHENTICATED_FAILED\r\n", other = "X-AACCOUNTID: 712020:a0000002\r\n";
	const auto c = GENERATE_COPY(values<Case>({
	    {201, MY_HEADER, LoginVerdict::PROVEN},
	    {404, MY_HEADER, LoginVerdict::PROVEN},
	    {404, string(MY_HEADER) + "X-Seraph-LoginReason: OK\r\n", LoginVerdict::PROVEN},
	    {404, failed, LoginVerdict::DEAD},
	    {201, failed, LoginVerdict::DEAD}, // a project that is open to everybody
	    {201, failed + other, LoginVerdict::DEAD},
	    {401, "", LoginVerdict::DEAD},
	    {404, "", LoginVerdict::NOT_KNOWN},
	    {201, "X-Seraph-LoginReason: OK\r\n", LoginVerdict::NOT_KNOWN},
	    {201, "X-AACCOUNTID:\r\n", LoginVerdict::NOT_KNOWN},
	    {201, other, LoginVerdict::NOT_KNOWN},
	    {201, string(MY_HEADER) + other, LoginVerdict::NOT_KNOWN},
	}));
	INFO(c.status << " " << c.headers);
	Played played(JSON_TYPE + c.headers, "{}", c.status);
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(played.server));
	const auto site = Get(db.con, "j");
	Response me {200, {}, string(R"({"accountId": ")") + ME + "\"}"};
	site->ReadMyself(me); // as staging does
	const auto writer = WriterOf(db.con, site);
	CHECK(writer->Write(Create(*site), NEVER, false).login == c.login);
	CHECK(writer->Read(site->Api().Fetch({"10001"}, {}), NEVER).login == c.login);
}

TEST_CASE("the login is proven by the text of /myself where a proxy cuts the header", "[write][login]") {
	struct Case {
		string headers, body;
		LoginVerdict login;
	};
	const string mine = R"({"accountId": "712020:a0000001"})", other = R"({"accountId": "712020:a0000002"})";
	const auto c = GENERATE_COPY(values<Case>({
	    {"", mine, LoginVerdict::PROVEN},
	    {MY_HEADER, mine, LoginVerdict::PROVEN},
	    {"", other, LoginVerdict::NOT_KNOWN},
	    {MY_HEADER, other, LoginVerdict::NOT_KNOWN},
	    {"X-AACCOUNTID: 712020:a0000002\r\n", mine, LoginVerdict::NOT_KNOWN},
	    {"", "{}", LoginVerdict::NOT_KNOWN},
	    {"", "{", LoginVerdict::NOT_KNOWN},
	    {"X-Seraph-LoginReason: AUTHENTICATED_FAILED\r\n", mine, LoginVerdict::DEAD},
	}));
	const bool asked_before = GENERATE(true, false);
	INFO(c.headers << c.body << asked_before);
	Played played(JSON_TYPE + c.headers, c.body);
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(played.server));
	const auto site = Get(db.con, "j");
	if (asked_before) {
		Response me {200, {}, mine};
		site->ReadMyself(me);
	}
	const auto writer = WriterOf(db.con, site);
	// the first who answers is us, if nobody was asked before
	const bool new_name = !asked_before && c.headers.empty() && c.body == other;
	CHECK(writer->Read(site->Api().Myself(), NEVER).login == (new_name ? LoginVerdict::PROVEN : c.login));
	// what came last does not change who we are
	const bool known = asked_before || c.login == LoginVerdict::PROVEN;
	CHECK(writer->Write(Create(*site), NEVER, false).login == (c.headers == MY_HEADER && known ? LoginVerdict::PROVEN
	                                                           : c.login == LoginVerdict::DEAD
	                                                               ? LoginVerdict::DEAD
																   : LoginVerdict::NOT_KNOWN));
}

TEST_CASE("a token that is revoked while a COMMIT runs", "[write][login]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	const auto writer = WriterOf(db.con, site);
	CHECK(writer->Read(site->Api().Myself(), NEVER).login == LoginVerdict::PROVEN);
	CHECK(writer->Write(Create(*site), NEVER, false).login == LoginVerdict::PROVEN);
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "revoke": true}])");
	const auto reply = writer->Write(Create(*site), NEVER, false);
	CHECK(reply.kind == Kind::ANSWERED);
	CHECK(reply.http_status >= 400);
	CHECK(reply.login == LoginVerdict::DEAD);
	CHECK(writer->Read(site->Api().Myself(), NEVER).login == LoginVerdict::DEAD);
}

TEST_CASE("the login is in nothing that comes back", "[write][secret]") {
	const string token = "very-secret-token", email = "admin@example.com";
	const auto basic = http::Base64Encode(email + ":" + token);
	const auto clean = [&](const string &text) {
		CHECK_THAT(text, !ContainsSubstring(token) && !ContainsSubstring(basic));
	};
	const string echo = "Basic " + basic + " is " + token;
	const string type = GENERATE("application/json", "text/html");
	const int status = GENERATE(201, 400, 429);
	const string body = type == "text/html"
	                        ? "<p>" + echo + "</p>"
	                        : R"({"errorMessages": [")" + echo + R"("], "emailAddress": ")" + email + "\"}";
	Played proxy("Content-Type: " + type + "\r\nX-Echo: " + echo + "\r\n", body, status);
	Db db;
	db.Do("CALL enable_logging('HTTP')");
	db.Do("SET jira_max_retries = 0");
	db.Secret("j", email, token, UrlOf(proxy.server));
	const auto site = Get(db.con, "j");
	const auto writer = WriterOf(db.con, site);
	auto request = Create(*site);
	request.target += "/" + token;
	for (const auto &reply : {writer->Write(request, NEVER, false), writer->Read(site->Api().Myself(), NEVER)}) {
		CHECK(reply.kind == Kind::ANSWERED);
		CHECK(reply.http_status == status);
		CHECK_THAT(reply.body, ContainsSubstring("*** is ***"));
		clean(reply.body);
		clean(reply.cause);
		if (type != "text/html") { // it can be the value of a field, which is compared
			CHECK_THAT(reply.body, ContainsSubstring(email));
			CHECK(reply.json);
		}
	}
	// a token as the name of a host, to have it in the text of a failure
	db.Secret("j", email, "nohost", "https://nohost.invalid");
	const auto nowhere = Get(db.con, "j");
	const auto failed = WriterOf(db.con, nowhere)->Write(Create(*nowhere), NEVER, false);
	CHECK(failed.kind == Kind::NOT_SENT);
	CHECK_THAT(failed.cause, ContainsSubstring("***.invalid") && !ContainsSubstring("nohost"));

	const auto logs = db.con.Query("SELECT message FROM duckdb_logs WHERE type = 'HTTP'");
	REQUIRE_FALSE(logs->HasError());
	int lines = 0;
	for (auto &row : *logs) {
		clean(row.template GetValue<string>(0));
		lines++;
	}
	CHECK(lines >= 3);
}

TEST_CASE("what an answer is", "[write]") {
	struct Case {
		string type, body;
		bool json;
		string read;
	};
	const auto c = GENERATE(values<Case>({
	    {"application/json", R"({"a": "x\ud83d"})", true, R"({"a": "x\ufffd"})"},
	    {"application/json;charset=UTF-8", "\n [1]", true, "\n [1]"},
	    {"application/json;charset=UTF-8", "Client must be authenticated", false, "Client must be authenticated"},
	    {"application/json", "<html>", false, "<html>"},
	    {"text/html", "{}", false, "{}"},
	    {"application/json", "", false, ""},
	}));
	INFO(c.type << " " << c.body);
	Played played("Content-Type: " + c.type + "\r\n", c.body);
	Db db;
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(played.server));
	const auto site = Get(db.con, "j");
	const auto reply = WriterOf(db.con, site)->Write(Create(*site), NEVER, false);
	CHECK(reply.json == c.json);
	CHECK_THAT(reply.body, Is(c.read));
}

TEST_CASE("a change that Jira puts off", "[write][pause]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	const Timer timer;
	SECTION("waits and is sent again") {
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429}])");
		const auto reply = WriterOf(db.con, site)->Write(Create(*site, "Put off"), NEVER, false);
		CHECK(reply.http_status == 201);
		CHECK(timer.Seconds() > 0.9);
		CHECK(db.Asked(BULK) == 2);
		CHECK(db.Issues("Put off") == 1);
	}
	SECTION("as often as jira_max_retries says") {
		db.Do("SET jira_max_retries = 1");
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "times": 9}])");
		const auto reply = WriterOf(db.con, site)->Write(Create(*site), NEVER, false);
		CHECK(reply.kind == Kind::ANSWERED);
		CHECK(reply.http_status == 429);
		CHECK(reply.retry_after == 1000);
		CHECK_FALSE(reply.for_one_issue);
		CHECK(db.Asked(BULK) == 2);
	}
	SECTION("longer than jira_max_retry_wait") {
		db.Do("SET jira_max_retry_wait = 5");
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "headers": {"Retry-After": "60"}}])");
		const auto writer = WriterOf(db.con, site);
		const auto reply = writer->Write(Create(*site), NEVER, false);
		CHECK(reply.http_status == 429);
		CHECK(reply.retry_after == 60000);
		// the next one is not sent, instead of waiting for nothing; also a read
		for (const auto &next :
		     {writer->Write(Create(*site), NEVER, false), writer->Read(site->Api().Myself(), NEVER)}) {
			CHECK(next.kind == Kind::NOT_SENT);
			CHECK(next.retry_after > 50000);
			CHECK_THAT(next.cause, StartsWith("the site asked for a pause, and ") &&
			                           ContainsSubstring("jira_max_retry_wait allows 5. Try again later"));
		}
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteWriter another(context, site); }),
		           StartsWith("jira: the site asked for a pause, and "));
		CHECK(timer.Seconds() < 4);
		CHECK(db.Asked(BULK) == 1);
		CHECK(db.Asked(MYSELF) == 0);
	}
	SECTION("also a short pause comes back if a new look is needed") {
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "headers": {"Retry-After": "0"}}])");
		const auto reply = WriterOf(db.con, site)->Write(Create(*site), NEVER, true);
		CHECK(reply.http_status == 429);
		CHECK(reply.retry_after == 0);
		CHECK(db.Asked(BULK) == 1);
	}
	SECTION("for one issue: the others go on") {
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429,
		               "headers": {"Retry-After": "60", "RateLimit-Reason": "jira-per-issue-on-write"}}])");
		const auto writer = WriterOf(db.con, site);
		const auto reply = writer->Write(Create(*site), NEVER, true);
		CHECK(reply.http_status == 429);
		CHECK(reply.for_one_issue);
		CHECK(reply.retry_after == 60000);
		CHECK(writer->Write(Create(*site), NEVER, true).http_status == 201);
		CHECK(timer.Seconds() < 4);
	}
}

TEST_CASE("a change that needs a new look comes back instead of waiting", "[write][pause]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	const auto writer = WriterOf(db.con, site);
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "headers": {"Retry-After": "4"}}])");
	const Timer timer;
	const auto reply = writer->Write(Create(*site, "Looked at"), NEVER, true);
	CHECK(reply.kind == Kind::ANSWERED);
	CHECK(reply.http_status == 429);
	CHECK(reply.retry_after == 4000);
	// the pause is not over: what was read before would be old when it is
	const auto early = writer->Write(Create(*site, "Looked at"), NEVER, true);
	CHECK(early.kind == Kind::NOT_SENT);
	CHECK(early.retry_after > 1000);
	CHECK(early.retry_after <= 4000);
	CHECK_FALSE(early.cancelled);
	CHECK(timer.Seconds() < 2);
	CHECK(db.Asked(BULK) == 1);
	CHECK(writer->Read(site->Api().Myself(), NEVER).http_status == 200); // waits for its end
	CHECK(timer.Seconds() > 3.9);
	CHECK(writer->Write(Create(*site, "Looked at"), NEVER, true).http_status == 201);
	CHECK(db.Issues("Looked at") == 1);
}

TEST_CASE("a cancel waits for the answer of a change that is out", "[write][cancel]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	const auto writer = WriterOf(db.con, site);
	SECTION("out") {
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "delay_ms": 800}])");
		const auto reply = writer->Write(Create(*site, "Out already"), After(milliseconds(200)), false);
		CHECK(reply.kind == Kind::ANSWERED);
		CHECK(reply.http_status == 201);
		CHECK_FALSE(reply.cancelled);
		CHECK(db.Issues("Out already") == 1);
	}
	SECTION("in a pause") {
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "headers": {"Retry-After": "30"}}])");
		const Timer timer;
		const auto reply = writer->Write(Create(*site), After(milliseconds(500)), false);
		CHECK(reply.kind == Kind::NOT_SENT);
		CHECK(reply.cancelled);
		CHECK(timer.Seconds() < 3);
		CHECK(db.Asked(BULK) == 1);
	}
	SECTION("before") {
		const auto reply = writer->Write(Create(*site), After(milliseconds(0)), false);
		CHECK(reply.kind == Kind::NOT_SENT);
		CHECK(reply.cancelled);
		CHECK_THAT(reply.cause, Is("cancelled"));
		CHECK(db.Asked(BULK) == 0);
	}
	SECTION("a canceller that throws is a cancel") {
		http::Canceller broken;
		broken.stopped = []() -> bool {
			throw InvalidInputException("no context");
		};
		CHECK(writer->Write(Create(*site), broken, false).kind == Kind::NOT_SENT);
		CHECK(writer->Read(site->Api().Myself(), broken).cancelled);
		CHECK(db.Asked(BULK) == 0);
	}
}

TEST_CASE("several COMMITs at once", "[write]") {
	MockDb db;
	const auto site = Get(db.con, "j");
	std::atomic<int> created {0};
	std::vector<std::thread> threads;
	for (int t = 0; t < 4; t++) {
		threads.emplace_back([&] {
			Connection con(db.db);
			std::unique_ptr<SiteWriter> writer;
			con.context->RunFunctionInTransaction([&] { writer.reset(new SiteWriter(*con.context, site)); });
			writer->Read(site->Api().Myself(), NEVER);
			for (int i = 0; i < 5; i++) {
				const auto reply = writer->Write(Create(*site, "One of many"), NEVER, i % 2);
				created += reply.http_status == 201 && reply.login == LoginVerdict::PROVEN;
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(created == 20);
	CHECK(db.Issues("One of many") == 20);
}

// 65 s: TESTS='[slow]' test/duckdb/run.sh build/site
TEST_CASE("a change may take longer than a read", "[.][slow]") {
	site::Site late({}, [](site::Peer &peer) {
		site::Asked asked;
		while (peer.Next(asked)) {
			std::this_thread::sleep_for(std::chrono::seconds(65));
			peer.Answer(201, MY_HEADER, "{}");
		}
	});
	Db db;
	db.Do("SET jira_max_retries = 0");
	db.Secret("j", "admin@example.com", "mock-token", UrlOf(late));
	const auto site = Get(db.con, "j");
	const auto writing = WriterOf(db.con, site), reading = WriterOf(db.con, site);
	Reply read;
	std::thread reader([&] { read = reading->Read(site->Api().Myself(), NEVER); });
	const auto written = writing->Write(Create(*site), NEVER, false);
	reader.join();
	CHECK(written.kind == Kind::ANSWERED);
	CHECK(written.http_status == 201);
	CHECK(read.kind == Kind::LOST);
	CHECK_THAT(read.cause, Is("no data from localhost in time"));
}
