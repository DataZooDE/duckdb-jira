// The login of a user while something runs (docs/design/login.md, 3, 5 and 6): when a token is renewed and when not,
// that no login is lost, and what a statement says that gets none. Against the mock (run.sh).
#include "login_db.hpp"

#include <catch2/generators/catch_generators.hpp>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;
using std::chrono::milliseconds;

namespace {

constexpr const char *FETCH = "/issue/bulkfetch";
constexpr const char *PAGE = "/search/jql";
constexpr const char *ROWS = "SELECT string_agg(id || ' ' || summary || ' ' || status.name, '|' ORDER BY id) FROM ";
//! Every column, so that a page has few issues. The addresses in Jira's own texts are those that were asked.
constexpr const char *ALL = "SELECT count(*) || ' ' || bit_xor(hash(regexp_replace(i::VARCHAR, "
                            "'/ex/jira/[0-9a-f-]+', '', 'g'))) FROM ";
constexpr const char *ANOTHER = "jira: secret 'acme' is for another site, user or provider than when it was attached. "
                                "DETACH and ATTACH again";
constexpr const char *SIGNED_IN_AGAIN =
    "jira: secret 'acme' was signed in again while this statement ran. Run the statement again";
constexpr const char *NO_LOGIN = "jira: secret 'acme' has no login yet. Sign in: CALL jira_login('acme')";
constexpr const char *PING = "SELECT user_name FROM jira_ping('acme')";

const http::Canceller NEVER;

std::shared_ptr<SiteLogin> LoginOf(Connection &con, const string &secret = "acme") {
	std::shared_ptr<SiteLogin> login;
	In(con, [&](ClientContext &context) { login = SiteLogin::Of(context, ReadSecret(context, secret)); });
	return login;
}

std::shared_ptr<http::Authenticator> HeaderOf(Connection &con, const std::shared_ptr<SiteLogin> &login) {
	std::shared_ptr<http::Authenticator> header;
	In(con, [&](ClientContext &context) { header = login->ForStatement(context); });
	return header;
}

string ErrorIn(const std::function<void()> &what) {
	try {
		what();
	} catch (std::exception &e) {
		return ErrorData(e).RawMessage();
	}
	return "no error";
}

bool EndsIn(const string &path, const string &end) {
	return StringUtil::EndsWith(path, end);
}

//! A LoginDb with a login and the catalog j, and all issues as an API token reads them.
struct SignedIn : LoginDb {
	LoginRecord login;
	string rows;

	explicit SignedIn(std::shared_ptr<SecretFolder> folder_p = std::make_shared<SecretFolder>(), bool persistent = true)
	    : LoginDb(std::move(folder_p)) {
		Begin(persistent);
	}
	explicit SignedIn(LoginDb &other) : LoginDb(other.folder, other.between) {
		Begin(true);
	}
	void Begin(bool persistent) {
		rows = WithApiToken(ROWS);
		Create(persistent);
		login = SignIn();
		Do("ATTACH '' AS j (TYPE jira, SECRET acme, READ_ONLY false)");
		*token_requests = 0;
	}
	string WithApiToken(const string &what) {
		Do("CREATE OR REPLACE SECRET truth (TYPE jira, SITE '" + between->Url() +
		   "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		Do("ATTACH '' AS t (TYPE jira, SECRET truth)");
		const auto got = One(what + "t.issues i");
		Do("DETACH t");
		return got;
	}
	//! The stored access token, as another process or time would leave it: ended long ago.
	void EndStored(int64_t expires_at = 1) {
		const auto stored = Stored();
		auto now = stored->Look();
		now.login.tokens.expires_at = expires_at;
		REQUIRE(stored->Keep(now.login.login_id, now.login.tokens, [](const string &) { return true; }).kept ==
		        StoredLogin::Kept::STORED);
		datazoo::oauth2::TokenAnswer none; // and this process holds none
		TokensOfProcess().Seed(LoginOf(con)->TokenIdentity(), none);
	}
	LoginTokens InFile() {
		return Stored()->Look().login.tokens;
	}
};

} // namespace

TEST_CASE("a scan over three token lives brings every row", "[renewal][scan]") {
	SignedIn db;
	db.Control("/__mock/change", R"({"add_issues": 600, "project": "DEV"})");
	const auto rows = db.WithApiToken(ALL);
	CHECK_THAT(rows, StartsWith("681 "));
	SECTION("one stream, two renewals in one scan") {
		db.Do("SET jira_max_streams = 1");
		std::atomic<int> pages {0};
		db.Watch([&](const string &, const string &path, Between::Fault &) {
			if (EndsIn(path, FETCH)) {
				const auto page = pages++;
				if (page == 2 || page == 5) { // 3 is page 2 again
					LoginDb::EndTokens(page);
				}
			}
			return false;
		});
		CHECK(db.One(string(ALL) + "j.issues i") == rows);
		CHECK(pages > 6);
		CHECK(*db.token_requests == 2);
	}
	SECTION("16 streams, one renewal at a time, also when its answer is dropped") {
		const bool dropped = GENERATE(false, true);
		CAPTURE(dropped);
		db.Do("SET jira_max_streams = 16");
		db.Do("SET threads = 16");
		for (int life = 1; life <= 2; life++) {
			if (dropped) {
				db.Faults(R"([{"path": "/oauth/token", "drop": "after"}])");
			}
			std::atomic<int> pages {0};
			db.Watch([&](const string &, const string &path, Between::Fault &) {
				if (EndsIn(path, FETCH) && pages++ == 3) {
					LoginDb::EndTokens(life);
				}
				return false;
			});
			CHECK(db.One(string(ALL) + "j.issues i") == rows);
			CHECK(*db.token_requests == life * (dropped ? 2 : 1));
		}
	}
	SECTION("one search, whose nextPageToken goes on with the next access token (J-185)") {
		// one request at a time: beside the search, an issue/bulkfetch could meet both ends, which are an hour apart
		db.Do("SET jira_max_streams = 1");
		db.Control("/__mock/config", R"({"max_id_page": 100})");
		std::atomic<int> pages {0};
		db.Watch([&](const string &, const string &path, Between::Fault &) {
			if (EndsIn(path, PAGE)) {
				const auto page = pages++;
				if (page == 2 || page == 5) {
					LoginDb::EndTokens(page);
				}
			}
			return false;
		});
		CHECK(db.One(string(ALL) + "j.issues i") == rows);
		CHECK(pages > 6);
		CHECK(*db.token_requests == 2);
	}
	db.Watch(nullptr);
	// the newest one is in the file, and good
	const auto kept = db.InFile();
	CHECK(kept.refresh_token != db.login.tokens.refresh_token);
	*db.token_requests = 0;
	db.Do(PING);
	CHECK(*db.token_requests == 0);
	RenewElsewhere(kept.refresh_token);
}

TEST_CASE("many threads that need a token share one renewal", "[renewal][threads]") {
	SignedIn db;
	const auto login = LoginOf(db.con);
	const auto header = HeaderOf(db.con, login);
	const auto first = header->Authorization("", NEVER);
	CHECK_THAT(first, Is("Bearer " + db.login.tokens.access_token));
	CHECK(*db.token_requests == 0);
	std::vector<string> got(16), errors(16);
	std::vector<std::thread> threads;
	for (size_t i = 0; i < got.size(); i++) {
		threads.emplace_back([&, i] { errors[i] = ErrorIn([&] { got[i] = header->Authorization(first, NEVER); }); });
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(*db.token_requests == 1);
	const auto kept = db.InFile();
	for (size_t i = 0; i < got.size(); i++) {
		CHECK_THAT(errors[i], Is("no error"));
		CHECK_THAT(got[i], Is("Bearer " + kept.access_token));
	}
	CHECK_THAT(header->Authorization("", NEVER), Is("Bearer " + kept.access_token));
}

TEST_CASE("threads that wait for a renewal that fails get its whole text", "[renewal][threads]") {
	SignedIn db;
	auto header = HeaderOf(db.con, LoginOf(db.con));
	const auto first = header->Authorization("", NEVER);
	db.Watch([&](const string &, const string &path, Between::Fault &fault) {
		if (path != TOKEN) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100)); // so that most of them wait for this one
		fault = Refusal(403, "invalid_grant", "Unknown or invalid refresh token.");
		return true;
	});
	std::vector<string> errors(16);
	std::vector<std::thread> threads;
	for (auto &error : errors) {
		threads.emplace_back([&] { error = ErrorIn([&] { header->Authorization(first, NEVER); }); });
	}
	for (auto &thread : threads) {
		thread.join();
	}
	for (auto &error : errors) {
		CHECK_THAT(error, Is("jira: the login of secret 'acme' has expired or was revoked (invalid_grant: Unknown or "
		                     "invalid refresh token). Sign in again: CALL jira_login('acme')"));
	}
}

TEST_CASE("a stored token is used if it is good for more than a minute", "[renewal][file]") {
	SignedIn db;
	const auto now = [] {
		return http::Clock::System().UnixSeconds();
	};
	SECTION("59 s") {
		db.EndStored(now() + 59);
		db.Do(PING);
		CHECK(*db.token_requests == 1);
	}
	SECTION("61 s") {
		int64_t begun;
		do { // on a slow machine a second can pass before it is looked at
			begun = now();
			*db.token_requests = 0;
			db.EndStored(begun + 61);
			db.Do(PING);
		} while (now() != begun);
		CHECK(*db.token_requests == 0);
	}
}

TEST_CASE("the names of a user's login", "[renewal][identity]") {
	SignedIn db;
	const auto before = LoginOf(db.con);
	CHECK(before->TokenIdentity() != before->MemoryIdentity());
	const auto site = Get(db.con, "acme");
	CHECK_THAT(site->Base().Text(), Is(db.between->Url() + "/ex/jira/" + db.login.cloud_id));
	site->Recent().Remember({"10001"}, std::chrono::steady_clock::now());
	SECTION("the same person again: own changes are still found, the old tokens are not used") {
		db.SignIn();
		const auto now = Get(db.con, "acme");
		CHECK(LoginOf(db.con)->TokenIdentity() != before->TokenIdentity());
		CHECK(LoginOf(db.con)->MemoryIdentity() == before->MemoryIdentity());
		CHECK_FALSE(now->SameLogin(*site));
		CHECK(&now->Recent() == &site->Recent());
		CHECK(&now->Names() == &site->Names());
		// the catalog goes on
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		// a statement that had read the old one does not
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { site->Ask(context, site->Api().Myself()); }),
		           Is("jira: secret 'acme' was changed after this statement had read it. Run the statement again"));
	}
	SECTION("another person: nothing is shared") {
		db.SignIn(AGENT);
		const auto now = Get(db.con, "acme");
		CHECK(LoginOf(db.con)->MemoryIdentity() != before->MemoryIdentity());
		CHECK(&now->Recent() != &site->Recent());
		CHECK_THAT(db.Error("FROM j.issues"), Is(ANOTHER));
	}
	SECTION("other scopes can show other issues") {
		db.SignIn(ADMIN, "read:jira-user read:jira-work");
		CHECK(LoginOf(db.con)->MemoryIdentity() != before->MemoryIdentity());
	}
	SECTION("a new secret has no login, and is nobody else's") {
		db.Create();
		CHECK_THAT(db.Error("FROM j.issues"), Is(NO_LOGIN));
		CHECK_THAT(db.Error("ATTACH '' AS k (TYPE jira, SECRET acme)"), Is(NO_LOGIN));
		CHECK_THAT(db.Error(PING), Is(NO_LOGIN));
		db.SignIn();
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	}
	CHECK(*db.token_requests == 0);
}

TEST_CASE("an issue made before a new login of the same person is found after it", "[renewal][identity]") {
	SignedIn db;
	db.Control("/__mock/config", R"({"index_lag": 3600})");
	db.Do("INSERT INTO j.issues (project, issue_type, summary) VALUES ({'key': 'DEV'}, {'name': 'Task'}, 'My own')");
	db.SignIn();
	CHECK(db.One("SELECT count(*) FROM j.issues WHERE summary = 'My own'") == "1");
}

TEST_CASE("nothing is renewed that cannot be stored", "[renewal][file]") {
	SignedIn db;
	if (!db.folder->CanBeLocked()) {
		SKIP("the rights of a folder stop nobody here");
	}
	SECTION("before the renewal: L29") {
		db.EndTokens(1);
		db.folder->MayWrite(false);
		const auto text = db.Error("FROM j.issues");
		CHECK_THAT(text, StartsWith("jira: the access token of secret 'acme' has ended, and a new one could not be "
		                            "stored: ") &&
		                     EndsWith(". Nothing was renewed, so the login is still good. Correct it and run the "
		                              "statement again"));
		CHECK(*db.token_requests == 0);
		db.folder->MayWrite(true);
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 1);
	}
	SECTION("a good token is used all the same") {
		db.folder->MayWrite(false);
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 0);
	}
	SECTION("while its request is out: the login goes on in memory until it can be stored") {
		db.EndTokens(1);
		db.Watch([&](const string &, const string &path, Between::Fault &) {
			if (path == TOKEN) {
				db.folder->MayWrite(false);
			}
			return false;
		});
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(db.InFile().refresh_token == db.login.tokens.refresh_token);
		CHECK(*db.token_requests == 1);
		db.Watch(nullptr);
		SECTION("no second renewal is started on top of it") {
			db.EndTokens(2);
			CHECK_THAT(db.Error("FROM j.issues"),
			           StartsWith("jira: the login of secret 'acme' was renewed but could not be stored: ") &&
			               EndsWith(". It is only in this DuckDB process: correct that and run the statement again "
			                        "before you close DuckDB"));
			CHECK(*db.token_requests == 1);
			db.folder->MayWrite(true);
			CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
			CHECK(*db.token_requests == 2);
		}
		SECTION("it outlives the last catalog, and the next statement stores it") {
			const auto logins = TokensOfProcess().Logins();
			db.Do("DETACH j");
			CHECK(TokensOfProcess().Logins() == logins);
			db.folder->MayWrite(true);
			db.Do(PING);
			CHECK(*db.token_requests == 1);
			CHECK(db.InFile().refresh_token != db.login.tokens.refresh_token);
			CHECK(TokensOfProcess().Logins() == logins - 1);
		}
	}
}

TEST_CASE("the tokens go with the last user of a login", "[renewal][forget]") {
	SignedIn db;
	db.Do("ATTACH '' AS k (TYPE jira, SECRET acme)");
	const auto logins = TokensOfProcess().Logins();
	db.Do("DETACH j");
	CHECK(TokensOfProcess().Logins() == logins);
	{
		// a statement can outlive its catalog
		const auto header = HeaderOf(db.con, LoginOf(db.con));
		db.Do("DETACH k");
		CHECK(TokensOfProcess().Logins() == logins);
		CHECK_THAT(header->Authorization("", NEVER), Is("Bearer " + db.login.tokens.access_token));
	}
	CHECK(TokensOfProcess().Logins() == logins - 1);
	db.Do(PING); // and are read again
	CHECK(*db.token_requests == 0);
	CHECK(TokensOfProcess().Logins() == logins - 1);
}

TEST_CASE("another process's tokens are used, not renewed again", "[renewal][processes]") {
	LoginDb other;
	SignedIn db(other);
	db.Control("/__mock/config", R"({"oauth": {"refresh_ends_access": true}})");
	const auto renew_there = [&] {
		const auto stored = other.Stored();
		const auto now = stored->Look().login;
		const auto tokens = RenewElsewhere(now.tokens.refresh_token);
		REQUIRE(stored->Keep(now.login_id, tokens, [](const string &) { return true; }).kept ==
		        StoredLogin::Kept::STORED);
		return tokens;
	};
	db.Do(PING);
	SECTION("ours is refused") {
		const auto theirs = renew_there();
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 0);
		CHECK_THAT(HeaderOf(db.con, LoginOf(db.con))->Authorization("", NEVER), Is("Bearer " + theirs.access_token));
		SECTION("and theirs is known to every text") {
			CHECK_THAT(Get(db.con, "acme")->Redactor()(theirs.access_token + " " + theirs.refresh_token),
			           Is("*** ***"));
		}
	}
	SECTION("they are faster while ours is out") {
		db.Control("/__mock/config", R"({"oauth": {"refresh_ends_access": false}})");
		db.EndTokens(1);
		LoginTokens theirs;
		db.Watch([&](const string &, const string &path, Between::Fault &) {
			if (path == TOKEN && theirs.access_token.empty()) {
				theirs = renew_there();
			}
			return false;
		});
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 1);
		// everybody has the same ones
		CHECK(db.InFile().refresh_token == theirs.refresh_token);
		CHECK_THAT(HeaderOf(db.con, LoginOf(db.con))->Authorization("", NEVER), Is("Bearer " + theirs.access_token));
	}
	SECTION("our refresh token is refused, but there is a newer one") {
		const string code = GENERATE("unauthorized_client", "invalid_grant");
		CAPTURE(code);
		db.Control("/__mock/config", R"({"oauth": {"refresh_ends_access": false}})");
		db.EndTokens(1);
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			if (path != TOKEN) {
				return false;
			}
			renew_there();
			fault = Refusal(403, code, "refresh_token is invalid");
			return true;
		});
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 1);
	}
}

TEST_CASE("another login in the file", "[renewal][processes]") {
	LoginDb other;
	SignedIn db(other);
	SECTION("a good token is used until it ends") {
		other.SignIn(AGENT);
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	}
	SECTION("of the same person") {
		other.SignIn();
		db.EndTokens(1);
		db.EndTokens(0); // theirs is good
		TokensOfProcess().Seed(LoginOf(db.con)->TokenIdentity(), datazoo::oauth2::TokenAnswer());
		CHECK_THAT(db.Error("FROM j.issues"), Is(SIGNED_IN_AGAIN));
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	}
	SECTION("of another person") {
		other.SignIn(AGENT);
		TokensOfProcess().Seed(LoginOf(db.con)->TokenIdentity(), datazoo::oauth2::TokenAnswer());
		CHECK_THAT(db.Error("FROM j.issues"), Is(SIGNED_IN_AGAIN));
		CHECK_THAT(db.Error("FROM j.issues"), Is(ANOTHER));
		db.Do("DETACH j");
		db.Do("ATTACH '' AS j (TYPE jira, SECRET acme)");
	}
	SECTION("none: the secret was replaced") {
		other.Create();
		TokensOfProcess().Seed(LoginOf(db.con)->TokenIdentity(), datazoo::oauth2::TokenAnswer());
		CHECK_THAT(db.Error("FROM j.issues"),
		           Is("jira: secret 'acme' was changed after this statement had read it. Run the statement again"));
		CHECK_THAT(db.Error("FROM j.issues"), Is(NO_LOGIN));
	}
	SECTION("the secret was dropped: this process goes on, and leaves no file") {
		db.Do(PING);
		other.Do("DROP PERSISTENT SECRET acme");
		REQUIRE(db.folder->Files() == 0);
		for (int life = 1; life <= 2; life++) {
			db.EndTokens(life);
			CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
			CHECK(*db.token_requests == life);
		}
		CHECK(db.folder->Files() == 0);
	}
	SECTION("and this process cannot take it over") {
		if (!db.folder->CanBeLocked()) {
			SKIP("the rights of a folder stop nobody here");
		}
		other.SignIn();
		TokensOfProcess().Seed(LoginOf(db.con)->TokenIdentity(), datazoo::oauth2::TokenAnswer());
		db.folder->MayWrite(false);
		CHECK_THAT(db.Error("FROM j.issues"),
		           StartsWith("jira: secret 'acme' was signed in again by another process, and this one cannot take "
		                      "the login over: ") &&
		               EndsWith(". Correct it, or restart DuckDB"));
	}
	CHECK(db.Asked(TOKEN) == *db.token_requests);
}

TEST_CASE("a login that cannot be renewed", "[renewal][texts]") {
	SignedIn db;
	const string l23 = "jira: Atlassian gave no access token for secret 'acme' (";
	SECTION("the consent was taken back") {
		db.Mock("/__mock/oauth/revoke", R"({"as": "admin@example.com"})");
		CHECK_THAT(db.Error("FROM j.issues"),
		           Is("jira: the login of secret 'acme' has expired or was revoked (invalid_grant: Unknown or invalid "
		              "refresh token). Sign in again: CALL jira_login('acme')"));
		db.SignIn();
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	}
	SECTION("unauthorized_client") {
		db.EndTokens(1);
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault = Refusal(403, "unauthorized_client", "refresh_token is invalid");
			return path == TOKEN;
		});
		CHECK_THAT(db.Error("FROM j.issues"),
		           Is("jira: the login of secret 'acme' has expired or was revoked (unauthorized_client: "
		              "refresh_token is invalid). Sign in again: CALL jira_login('acme')"));
		CHECK(*db.token_requests == 1);
	}
	SECTION("the client secret is wrong") {
		db.EndTokens(1);
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault = Refusal(401, "access_denied", "Unauthorized"); // J-189
			return path == TOKEN;
		});
		CHECK_THAT(db.Error("FROM j.issues"),
		           Is("jira: Atlassian refused the app of secret 'acme' (access_denied: Unauthorized). Check "
		              "CLIENT_ID and CLIENT_SECRET"));
	}
	SECTION("a lost answer, and the token is still good for some minutes") {
		db.EndTokens(1);
		db.Do("SET jira_max_retries = 0");
		db.Faults(R"([{"path": "/oauth/token", "drop": "after"}])");
		const auto text = db.Error("FROM j.issues");
		CHECK_THAT(text, StartsWith(l23) && EndsWith("). Try again within 10 minutes: the renewal may have worked, "
		                                             "and then the old login ends"));
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	}
	SECTION("a site that does not work") {
		db.EndTokens(1);
		db.Do("SET jira_max_retries = 0");
		db.Faults(R"([{"path": "/oauth/token", "status": 503}])");
		CHECK_THAT(db.Error("FROM j.issues"),
		           Is(l23 + "HTTP 503). Try again within 10 minutes: the renewal may have worked, and then the old "
		                    "login ends"));
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	}
	SECTION("too many requests: it surely did not work") {
		db.EndTokens(1);
		db.Do("SET jira_max_retries = 0");
		db.Faults(R"([{"path": "/oauth/token", "status": 429, "headers": {"Retry-After": "0"}}])");
		CHECK_THAT(db.Error("FROM j.issues"), Is(l23 + "HTTP 429). The login is still good; try again later"));
	}
	SECTION("nobody is there") {
		db.Do("CREATE OR REPLACE PERSISTENT SECRET acme (TYPE jira, PROVIDER oauth_authorization_code, SITE "
		      "'http://127.0.0.1:1', CLIENT_ID 'mock-app', CLIENT_SECRET 'mock-app-secret')");
		db.SignIn();
		db.EndStored();
		db.Do("SET jira_max_retries = 1");
		CHECK_THAT(db.Error(PING), Is(l23 + "cannot connect to 127.0.0.1:1). The login is still good; try again "
		                                    "later"));
	}
}

TEST_CASE("which 401 is worth a new token", "[renewal][401]") {
	SignedIn db;
	const auto ends = [&](const string &missing_token) {
		db.Control("/__mock/config", R"({"oauth": {"missing_token": ")" + missing_token + "\"}}");
		db.EndTokens(1);
	};
	SECTION("JSON and Jira's plain text") {
		ends(GENERATE("json", "text"));
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 1);
	}
	SECTION("not a page of a proxy") {
		ends("html");
		const string page = ": expected JSON, got HTML (a wrong site address, a login page or a proxy?). Check SITE of "
		                    "secret 'acme'";
		CHECK_THAT(db.Error("FROM j.issues"), Is("Jira 401 on POST /rest/api/3/search/jql" + page));
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteOf(context, "acme")->Me(context, true); }),
		           Is("Jira 401 on GET /rest/api/3/myself" + page));
		CHECK(*db.token_requests == 0);
	}
	SECTION("not a missing scope") {
		db.Control("/__mock/config", R"({"oauth": {"keeps_wider_scopes": false}})");
		db.SignIn(ADMIN, "read:jira-user"); // one without read:jira-work
		CHECK_THAT(db.Error("FROM j.issues"),
		           StartsWith("Jira 401 on ") &&
		               EndsWith(": Unauthorized; scope does not match. The login of secret 'acme' lacks a scope for "
		                        "this. It has: read:jira-user. Add the scope to your app, CREATE OR REPLACE the "
		                        "secret with it in OAUTH_SCOPE, then CALL jira_login('acme')"));
		CHECK(*db.token_requests == 0);
	}
	SECTION("a new token that is refused as well: L28, and no third one") {
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault.status = 401;
			fault.body = R"({"code": 401, "message": "Unauthorized"})";
			return EndsIn(path, "/myself");
		});
		CHECK_THAT(ErrorOf(db.con, [&](ClientContext &context) { SiteOf(context, "acme")->Me(context, true); }),
		           Is("Jira 401 on GET /rest/api/3/myself: Unauthorized. The site rejected the login of "
		              "secret 'acme'. Sign in again: CALL jira_login('acme')"));
		CHECK(*db.token_requests == 1);
	}
}

TEST_CASE("a temporary secret renews in memory", "[renewal][memory]") {
	SignedIn db(std::make_shared<SecretFolder>(), false);
	for (int life = 1; life <= 2; life++) {
		db.EndTokens(life);
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == life);
	}
	const auto now = db.InFile(); // as a new connection sees it
	CHECK(now.refresh_token != db.login.tokens.refresh_token);
	CHECK(db.folder->Files() == 0);
	// nothing but the secret holds it now
	db.Do("DETACH j");
	db.Do(PING);
	CHECK(*db.token_requests == 2);
	db.Do("DROP SECRET acme");
	CHECK_THAT(db.Error(PING), Is("jira: no secret named 'acme' of TYPE jira"));
}

TEST_CASE("the database is closed during a renewal", "[renewal][closed]") {
	LoginDb other;
	auto db = std::unique_ptr<SignedIn>(new SignedIn(other));
	auto header = HeaderOf(db->con, LoginOf(db->con));
	const auto first = header->Authorization("", NEVER);
	const auto before = db->InFile();
	const auto between = db->between;
	Moment out, closed;
	std::atomic<int> requests {0};
	between->Break([&](const string &, const string &path, Between::Fault &) {
		if (path == TOKEN && requests++ == 0) {
			out.Set();
			closed.Wait();
		}
		return false;
	});
	string got;
	std::thread renewal([&] {
		const auto error = ErrorIn([&] { got = header->Authorization(first, NEVER); });
		if (error != "no error") {
			got = error;
		}
	});
	CHECK(out.Wait());
	db.reset();
	closed.Set();
	renewal.join();
	// it was stored before the instance went
	const auto kept = other.Stored()->Look().login.tokens;
	CHECK(kept.refresh_token != before.refresh_token);
	CHECK_THAT(got, Is("Bearer " + kept.access_token));
	// after it nothing is sent any more
	CHECK_THAT(ErrorIn([&] { header->Authorization(got, NEVER); }), Is("jira: the database is closed"));
	CHECK(requests == 1);
	header.reset();
	between->Break(nullptr);
}

TEST_CASE("Ctrl-C during a renewal keeps the login", "[renewal][interrupt]") {
	SignedIn db;
	db.EndTokens(1);
	Moment out;
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (path == TOKEN) {
			db.con.Interrupt();
			out.Set();
			std::this_thread::sleep_for(milliseconds(200)); // the statement surely notices before the answer is there
		}
		return false;
	});
	const auto result = db.con.Query("FROM j.issues");
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	CHECK(out.Wait());
	CHECK(db.InFile().refresh_token != db.login.tokens.refresh_token);
	db.Watch(nullptr);
	CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
	CHECK(*db.token_requests == 1);
}

TEST_CASE("Ctrl-C while the token endpoint wants a pause does not wait", "[renewal][interrupt]") {
	SignedIn db;
	db.EndTokens(1);
	db.Faults(R"([{"path": "/oauth/token", "times": 100, "status": 429, "headers": {"Retry-After": "20"}}])");
	std::atomic<bool> stop {false};
	std::thread interrupt;
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (path == TOKEN && !stop.exchange(true)) {
			interrupt = std::thread([&] { // once the answer is there and the pause has begun
				std::this_thread::sleep_for(milliseconds(500));
				db.con.Interrupt();
			});
		}
		return false;
	});
	const auto start = std::chrono::steady_clock::now();
	const auto result = db.con.Query("FROM j.issues");
	const auto took = std::chrono::steady_clock::now() - start;
	REQUIRE(stop);
	interrupt.join();
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	CHECK(took < std::chrono::seconds(9)); // the time that a renewal which is out gets
}

TEST_CASE("a second consent that ends the first login (J-186)", "[renewal][processes]") {
	LoginDb other;
	SignedIn db(other);
	db.Control("/__mock/config", R"({"oauth": {"second_consent_ends_first": true}})");
	SECTION("in the same secret: the new login is found") {
		other.SignIn();
		db.EndTokens(1); // both have ended, and only the new one can be renewed
		CHECK_THAT(db.Error("FROM j.issues"), Is(SIGNED_IN_AGAIN));
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows);
		CHECK(*db.token_requests == 1);
	}
	SECTION("in another secret: the first one has to sign in again") {
		db.Mock("/__mock/oauth/login", R"({"as": "admin@example.com"})");
		CHECK(db.One(string(ROWS) + "j.issues") == db.rows); // its access token is still good
		db.EndTokens(1);
		CHECK_THAT(db.Error("FROM j.issues"),
		           Is("jira: the login of secret 'acme' has expired or was revoked (invalid_grant: Unknown or invalid "
		              "refresh token). Sign in again: CALL jira_login('acme')"));
		CHECK(*db.token_requests == 1);
	}
}

TEST_CASE("client credentials are asked for in JSON: if a form alone were taken (J-183), it is said",
          "[renewal][job]") {
	LoginDb db;
	db.Control("/__mock/config", R"({"oauth": {"form_only": true}})");
	db.Do("CREATE SECRET job (TYPE jira, PROVIDER oauth_client_credentials, SITE '" + db.between->Url() +
	      "', CLIENT_ID 'mock-service-client', CLIENT_SECRET 'mock-service-secret')");
	CHECK_THAT(
	    db.Error("SELECT ok FROM jira_ping('job')"),
	    Is("jira: Atlassian refused the credential of secret 'job' (invalid_request: Mock: client credentials are taken "
		   "as a form only). Check CLIENT_ID and CLIENT_SECRET"));
	CHECK(*db.token_requests == 1);
}

TEST_CASE("client credentials", "[renewal][job]") {
	LoginDb db;
	const auto create = [&](const string &name, const string &secret = "mock-service-secret") {
		db.Do("CREATE OR REPLACE SECRET " + name + " (TYPE jira, PROVIDER oauth_client_credentials, SITE '" +
		      db.between->Url() + "', CLIENT_ID 'mock-service-client', CLIENT_SECRET '" + secret + "')");
	};
	create("job");
	create("again");
	db.Do("ATTACH '' AS j (TYPE jira, SECRET job)");
	CHECK(db.One("SELECT count(*) > 50 FROM j.issues") == "true");
	db.Do("SELECT ok FROM jira_ping('again')"); // the same login
	CHECK(*db.token_requests == 1);
	CHECK(LoginOf(db.con, "job")->MemoryIdentity() == LoginOf(db.con, "again")->TokenIdentity());
	db.EndTokens(1);
	CHECK(db.One("SELECT count(*) > 50 FROM j.issues") == "true");
	CHECK(*db.token_requests == 2);
	const auto logins = TokensOfProcess().Logins();
	db.Do("DETACH j");
	CHECK(TokensOfProcess().Logins() == logins - 1);

	create("wrong", "not-the-secret");
	CHECK_THAT(
	    db.Error("FROM jira_ping('wrong')"),
	    Is("jira: Atlassian refused the credential of secret 'wrong' (invalid_client: Client authentication failed). "
		   "Check CLIENT_ID and CLIENT_SECRET"));
	db.Do("SET jira_max_retries = 0");
	db.Faults(R"([{"path": "/oauth/token", "status": 503}])");
	CHECK_THAT(db.Error("FROM jira_ping('job')"),
	           Is("jira: Atlassian gave no access token for secret 'job' (HTTP 503). The login is still good; try "
	              "again later"));
	CHECK(db.folder->Files() == 0);
}

TEST_CASE("a renewed token is in no text and no log", "[renewal][secret]") {
	SignedIn db;
	db.Do("CALL enable_logging('HTTP')");
	const auto before = Get(db.con, "acme"); // it does not renew itself
	const auto clean = before->Redactor();
	std::mutex lock;
	std::vector<string> tokens {db.login.tokens.access_token, db.login.tokens.refresh_token, "mock-app-secret"};
	db.between->Change([&](const string &path, int, Between::Response &response) {
		std::lock_guard<std::mutex> guard(lock);
		if (path == TOKEN) {
			tokens.push_back(TextIn(response.body, "access_token"));
			tokens.push_back(TextIn(response.body, "refresh_token"));
		} else if (EndsIn(path, PAGE) && response.status == 200) {
			string all;
			for (auto &token : tokens) {
				all += token + " ";
			}
			response.status = 400;
			response.set_content("{\"errorMessages\": [\"" + all + "\"]}", "application/json");
		}
	});
	db.EndTokens(1);
	CHECK_THAT(db.Error("FROM j.issues"), EndsWith("/search/jql: *** *** *** *** *** "));
	db.between->Change(nullptr);
	REQUIRE(tokens.size() == 5);
	const auto log = db.One("SELECT string_agg(message, ' ') FROM duckdb_logs WHERE type = 'HTTP'");
	CHECK_THAT(log, ContainsSubstring(TOKEN));
	for (auto &token : tokens) {
		CHECK_THAT(clean("x " + token), Is("x ***"));
		CHECK(log.find(token) == string::npos);
	}
	CHECK(db.One("SELECT count(*) FROM duckdb_secrets() WHERE secret_string LIKE '%mock-access%' OR secret_string LIKE "
	             "'%mock-refresh%'") == "0");
}
