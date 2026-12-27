// A COMMIT whose access token ends (docs/design/login.md, 5): no change is sent twice, one that was never sent is never
// called unknown, and one that may have arrived is never called "not sent". Against the mock (run.sh).
#include "jira_site_write.hpp"
#include "jira_write_api.hpp"
#include "login_db.hpp"

#include <catch2/generators/catch_generators.hpp>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;
using std::chrono::milliseconds;

namespace {

constexpr const char *BULK = "/issue/bulk";
constexpr const char *FETCH = "/issue/bulkfetch";
constexpr const char *TOKEN_401 = R"({"code": 401, "message": "Unauthorized"})";
constexpr const char *SCOPE_401 = R"({"code": 401, "message": "Unauthorized; scope does not match"})";
const string SEE = ". See jira_last_commit()";
const string AT_THE_START = ". Of 3 changes, 3 were skipped (not sent)" + SEE;
const string IN_THE_MIDDLE =
    ". Of 3 changes, 1 was applied and stays applied (Jira has no rollback) and 2 were skipped (not sent)" + SEE;

const string RUN_AGAIN = "run the transaction again" + AT_THE_START;
const string SEND_SKIPPED = "send only the skipped changes again" + IN_THE_MIDDLE;

const http::Canceller NEVER;

bool EndsIn(const string &path, const string &end) {
	return StringUtil::EndsWith(path, end);
}

Between::Fault Answer(int status, const string &body, const string &type = "application/json") {
	Between::Fault fault;
	fault.status = status;
	fault.body = body;
	fault.type = type;
	return fault;
}

struct CommitDb : LoginDb {
	LoginRecord login;
	std::shared_ptr<StoredLogin> stored;
	string identity;

	CommitDb() {
		Secret("truth");
		Do("ATTACH '' AS t (TYPE jira, SECRET truth)");
		Create();
		login = SignIn();
		stored = Stored();
		In(con, [&](ClientContext &context) { identity = TokenIdentityOf(ReadSecret(context, "acme")); });
		Do("ATTACH '' AS j (TYPE jira, SECRET acme, READ_ONLY false, ALLOW_DELETE true)");
		*token_requests = 0;
	}
	//! What a statement that failed says, without DuckDB's words before it.
	string Error(const string &sql) {
		const string start = "Failed to commit: ";
		const auto text = LoginDb::Error(sql);
		return text.compare(0, start.size(), start) == 0 ? text.substr(start.size()) : text;
	}
	static string Insert(const string &summary) {
		return "INSERT INTO j.issues (project, issue_type, summary) VALUES ({'key': 'SUP'}, {'name': 'Task'}, '" +
		       summary + "')";
	}
	//! Three changes, of three requests.
	void Stage() {
		Do("BEGIN");
		for (const string summary : {"one", "two", "three"}) {
			Do(Insert(summary));
		}
		*token_requests = 0;
	}
	//! The next request needs a new token, and that is known before it is sent. From any thread.
	void ForgetToken() {
		auto now = stored->Look().login;
		now.tokens.expires_at = 1;
		stored->Keep(now.login_id, now.tokens, [](const string &) { return true; });
		TokensOfProcess().Seed(identity, datazoo::oauth2::TokenAnswer());
	}
	//! What jira_last_commit() says of each change.
	string Log(const string &what = "status") {
		return One("SELECT string_agg(coalesce(" + what +
		           "::VARCHAR, 'NULL'), ', ' ORDER BY seq) FROM jira_last_commit()");
	}
	string Made(const string &summary) {
		return One("SELECT count(*) FROM t.issues WHERE summary = '" + summary + "'");
	}
};

} // namespace

TEST_CASE("a create that is answered 401", "[logincommit][401]") {
	CommitDb db;
	std::atomic<int> sent {0};
	SECTION("in JSON: one new token, the request once more, one issue") {
		db.Watch([&](const string &, const string &path, Between::Fault &) {
			if (EndsIn(path, BULK) && sent++ == 0) {
				LoginDb::EndTokens(1);
			}
			return false;
		});
		CHECK_THAT(db.Error(CommitDb::Insert("Pump leaks")), Is("no error"));
		CHECK(sent == 2);
		CHECK(*db.token_requests == 1);
		CHECK_THAT(db.Log(), Is("applied"));
		CHECK(db.Made("Pump leaks") == "1");
	}
	SECTION("in JSON, and the new token as well: no loop") {
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault = Answer(401, TOKEN_401);
			return EndsIn(path, BULK) && ++sent;
		});
		CHECK_THAT(
		    db.Error(CommitDb::Insert("Pump leaks")),
		    Is("Jira no longer accepts the login of secret 'acme'. Sign in again: CALL jira_login('acme'), then run "
			   "the transaction again. Of 1 change, 1 was skipped (not sent)" +
			   SEE));
		CHECK(sent == 2);
		CHECK(*db.token_requests == 1);
		CHECK_THAT(db.Log(), Is("skipped"));
		CHECK_THAT(db.Log("http_status"), Is("401"));
		CHECK(db.Made("Pump leaks") == "0");
	}
	SECTION("by a page: nobody knows what the site saw") {
		const bool made = GENERATE(false, true);
		db.Watch([&, made](const string &, const string &path, Between::Fault &fault) {
			fault = Answer(401, "<html>Sign in</html>", "text/html");
			fault.carried_out = made;
			return EndsIn(path, BULK) && ++sent;
		});
		CHECK_THAT(db.Error(CommitDb::Insert("Pump leaks")),
		           StartsWith("The outcome of 1 change is unknown (") || Is("no error")); // found by its marker
		CHECK(sent == 1);
		CHECK(*db.token_requests == 0);
		CHECK_THAT(db.Log(), Is(made ? "applied" : "unknown"));
		CHECK(db.Made("Pump leaks") == (made ? "1" : "0"));
	}
	SECTION("in plain text: a proxy can say that too") {
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault = Answer(401, "Client must be authenticated", "text/plain");
			return EndsIn(path, BULK) && ++sent;
		});
		const auto site = Get(db.con, "acme");
		std::unique_ptr<SiteWriter> writer; // a COMMIT looks for such a create for 30 s
		In(db.con, [&](ClientContext &context) { writer.reset(new SiteWriter(context, site)); });
		auto request = CloudWriteApi(site->Base())->Delete("10001");
		request.target = site->Base().prefix + "/rest/api/3" + BULK;
		const auto reply = writer->Write(request, NEVER, GENERATE(false, true));
		CHECK(reply.kind == Reply::Kind::ANSWERED);
		CHECK_FALSE(reply.json); // so it is not a refusal, but unknown
		CHECK_THAT(reply.stop, Is(""));
		CHECK(sent == 1);
		CHECK(*db.token_requests == 0);
	}
}

TEST_CASE("a COMMIT without a token says why, and never unknown", "[logincommit][texts]") {
	CommitDb db;
	db.Do("SET jira_max_retries = 0");
	db.Stage();
	const string expired = "the login of secret 'acme' has expired or was revoked (invalid_grant: Unknown or invalid "
	                       "refresh token). Sign in again: CALL jira_login('acme')";
	const string down = "Atlassian gave no access token for secret 'acme' (HTTP 503)";
	const string within = " within 10 minutes: the renewal may have worked, and then the old login ends";
	const string down_at_the_start = "Nothing was sent to Jira: " + down + ". Run the transaction again" + within;
	const string down_in_the_middle =
	    "The COMMIT stopped: " + down + ". Send only the skipped changes again" + within + IN_THE_MIDDLE;
	const string scope = "Unauthorized; scope does not match. The login of secret 'acme' lacks a scope for this. It "
	                     "has: read:jira-user read:jira-work write:jira-work. Add the scope to your app, CREATE OR "
	                     "REPLACE the secret with it in OAUTH_SCOPE, then CALL jira_login('acme')";
	std::atomic<int> sent {0};
	const auto down_from = [&](int change, const std::function<void()> &ends) {
		db.Watch([&, change, ends](const string &, const string &path, Between::Fault &fault) {
			if (path == TOKEN) {
				fault = Answer(503, "{}");
				return true;
			}
			if (EndsIn(path, BULK) && ++sent == change) {
				ends();
			}
			return false;
		});
	};
	SECTION("L21 at the start") {
		db.Mock("/__mock/oauth/revoke", R"({"as": "admin@example.com"})");
		CHECK_THAT(db.Error("COMMIT"), Is("Nothing was sent to Jira: " + expired + ", then " + RUN_AGAIN));
		CHECK_THAT(db.Log(), Is("skipped, skipped, skipped"));
		CHECK_THAT(db.Log("error_message"), StartsWith("not sent: " + expired + ", not sent: "));
	}
	SECTION("L21 in the middle") {
		db.Watch([&](const string &, const string &path, Between::Fault &) {
			if (EndsIn(path, BULK) && ++sent == 2) {
				LoginDb::Control("/__mock/oauth/revoke", R"({"as": "admin@example.com"})");
			}
			return false;
		});
		CHECK_THAT(db.Error("COMMIT"), Is("The COMMIT stopped: " + expired + ", then " + SEND_SKIPPED));
		CHECK_THAT(db.Log(), Is("applied, skipped, skipped"));
		CHECK(db.Made("two") == "0");
	}
	SECTION("L23 at the start") {
		db.EndTokens(1);
		down_from(-1, [] {});
		CHECK_THAT(db.Error("COMMIT"), Is(down_at_the_start + AT_THE_START));
		CHECK(sent == 0);
	}
	SECTION("L23 in the middle, after a 401") {
		down_from(2, [] { LoginDb::EndTokens(1); });
		CHECK_THAT(db.Error("COMMIT"), Is(down_in_the_middle));
		CHECK_THAT(db.Log(), Is("applied, skipped, skipped"));
		CHECK_THAT(db.Log("error_message"), ContainsSubstring("not sent: " + down));
		CHECK(sent == 2);
		CHECK(db.Made("two") == "0");
	}
	SECTION("L23 in the middle, before the change is sent") {
		down_from(1, [&] { db.ForgetToken(); });
		CHECK_THAT(db.Error("COMMIT"), Is(down_in_the_middle));
		CHECK_THAT(db.Log(), Is("applied, skipped, skipped"));
		CHECK_THAT(db.Log("http_status"), Is("201, NULL, NULL"));
		CHECK(sent == 1);
		CHECK(db.Made("two") == "0");
	}
	SECTION("L23 after the changes: they are made, and nobody could look at them") {
		down_from(3, [&] { db.ForgetToken(); });
		CHECK_THAT(db.Error("COMMIT"), Is("no error"));
		CHECK_THAT(db.Log(), Is("applied, applied, applied"));
		CHECK_THAT(db.Log("verification"), Is("unverifiable, unverifiable, unverifiable"));
		CHECK_THAT(db.Log("error_message"), ContainsSubstring("not read back (" + down));
		for (const string summary : {"one", "two", "three"}) {
			CHECK(db.Made(summary) == "1");
		}
	}
	SECTION("L25 at the start") {
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault = Answer(401, SCOPE_401);
			return EndsIn(path, "/myself");
		});
		CHECK_THAT(db.Error("COMMIT"), Is("Nothing was sent to Jira: Jira 401 on GET /rest/api/3/myself: " + scope +
		                                  ". Run the transaction again after that" + AT_THE_START));
		CHECK(*db.token_requests == 0);
	}
	SECTION("L25 in the middle") {
		db.Watch([&](const string &, const string &path, Between::Fault &fault) {
			fault = Answer(401, SCOPE_401);
			return EndsIn(path, BULK) && ++sent == 2;
		});
		CHECK_THAT(db.Error("COMMIT"), Is("The COMMIT stopped: Jira 401 on POST /rest/api/3/issue/bulk: " + scope +
		                                  ". Send only the skipped changes again after that" + IN_THE_MIDDLE));
		CHECK_THAT(db.Log(), Is("applied, skipped, skipped"));
		CHECK(sent == 2);
		CHECK(*db.token_requests == 0);
	}
	SECTION("L29") {
		if (!db.folder->CanBeLocked()) {
			SKIP("the rights of a folder stop nobody here");
		}
		const bool middle = GENERATE(false, true);
		if (middle) {
			db.Watch([&](const string &, const string &path, Between::Fault &) {
				if (EndsIn(path, BULK) && ++sent == 2) {
					db.folder->MayWrite(false);
					LoginDb::EndTokens(1);
				}
				return false;
			});
		} else {
			db.EndTokens(1);
			db.folder->MayWrite(false);
		}
		const auto text = db.Error("COMMIT");
		CHECK_THAT(text,
		           StartsWith(string(middle ? "The COMMIT stopped: " : "Nothing was sent to Jira: ") +
		                      "the access token of secret 'acme' has ended, and a new one could not be stored: ") &&
		               EndsWith(". Nothing was renewed, so the login is still good. Correct it, then " +
		                        (middle ? SEND_SKIPPED : RUN_AGAIN)));
		CHECK(*db.token_requests == 0);
	}
	SECTION("L29, but the login was renewed") {
		if (!db.folder->CanBeLocked()) {
			SKIP("the rights of a folder stop nobody here");
		}
		const bool middle = GENERATE(false, true);
		// the first new token cannot be stored, and has ended when the next one is needed
		db.Watch([&, middle](const string &, const string &path, Between::Fault &) {
			if (path == TOKEN) {
				db.folder->MayWrite(false);
			} else if (middle && EndsIn(path, BULK)) {
				sent++;
				if (sent != 2) { // of the first change, and of the second
					LoginDb::EndTokens(sent == 1 ? 1 : 2);
				}
			}
			return false;
		});
		if (!middle) {
			db.EndTokens(1);
			db.Do("SELECT ok FROM jira_ping('acme')");
			db.EndTokens(2);
		}
		const auto text = db.Error("COMMIT");
		CHECK_THAT(text,
		           StartsWith(string(middle ? "The COMMIT stopped: " : "Nothing was sent to Jira: ") +
		                      "the login of secret 'acme' was renewed but could not be stored: ") &&
		               EndsWith(". It is only in this DuckDB process: correct that, then " +
		                        string(middle ? "send only the skipped changes again" : "run the transaction again") +
		                        " before you close DuckDB" + (middle ? IN_THE_MIDDLE : AT_THE_START)));
		CHECK(*db.token_requests == 1);
		db.folder->MayWrite(true);
		db.Watch(nullptr);
		CHECK_THAT(db.Error(CommitDb::Insert("after that")), Is("no error"));
	}
	SECTION("L22: signed in again since the statements were run") {
		const auto before = db.stored->Look();
		auto another = db.login;
		another.login_id = "another";
		db.stored->SignIn(before, another);
		TokensOfProcess().Seed(db.identity, datazoo::oauth2::TokenAnswer());
		CHECK_THAT(db.Error("COMMIT"),
		           Is("Nothing was sent to Jira: secret 'acme' was signed in again while this statement ran. Run the "
		              "transaction again" +
		              AT_THE_START));
	}
}

TEST_CASE("a service account without the scope for a change", "[logincommit][texts]") {
	CommitDb db;
	db.Do("CREATE SECRET robot (TYPE jira, PROVIDER service_account, SITE '" + db.between->Url() +
	      "', API_TOKEN 'mock-service-token')");
	db.Do("DETACH j");
	db.Do("ATTACH '' AS j (TYPE jira, SECRET robot, READ_ONLY false)");
	db.Watch([&](const string &, const string &path, Between::Fault &fault) {
		fault = Answer(401, SCOPE_401);
		return EndsIn(path, BULK);
	});
	CHECK_THAT(
	    db.Error(CommitDb::Insert("Pump leaks")),
	    Is("The COMMIT stopped: Jira 401 on POST /rest/api/3/issue/bulk: Unauthorized; scope does not match. The "
		   "login of secret 'robot' lacks a scope for this. Add it to the token or credential in Atlassian "
		   "Administration. Run the transaction again after that. Of 1 change, 1 was skipped (not sent)" +
		   SEE));
	CHECK_THAT(db.Log(), Is("skipped"));
}

TEST_CASE("what was read is read again if a token had to be fetched", "[logincommit][again]") {
	CommitDb db;
	db.Do("SET jira_max_retries = 0");
	const string comment = "INSERT INTO j.comments (issue_id, body) SELECT id, 'On its way' FROM t.issues WHERE key = "
	                       "'SUP-1'";
	const string comments = "SELECT count(*) FROM t.comments WHERE body = 'On its way'";
	std::atomic<int> looks {0}, sent {0};
	db.Do("BEGIN");
	db.Do(comment);
	SECTION("that took two seconds") {
		db.Faults(R"([{"path": "/oauth/token", "delay_ms": 2000}])");
		db.Watch([&](const string &method, const string &path, Between::Fault &) {
			if (EndsIn(path, FETCH) && sent == 0 && looks++ == 0) {
				db.ForgetToken();
			}
			sent += method == "POST" && EndsIn(path, "/comment");
			return false;
		});
		CHECK_THAT(db.Error("COMMIT"), Is("no error"));
		CHECK(sent == 1);
	}
	SECTION("after a 401") {
		db.Watch([&](const string &method, const string &path, Between::Fault &) {
			looks += EndsIn(path, FETCH) && sent < 2;
			if (method == "POST" && EndsIn(path, "/comment") && sent++ == 0) {
				LoginDb::EndTokens(1);
			}
			return false;
		});
		CHECK_THAT(db.Error("COMMIT"), Is("no error"));
		CHECK(sent == 2);
	}
	CHECK(looks == 2);
	CHECK(*db.token_requests == 1);
	CHECK_THAT(db.Log(), Is("applied"));
	CHECK(db.One(comments) == "1");
}

TEST_CASE("a change that is looked at again, and that every token is refused for", "[logincommit][again]") {
	CommitDb db;
	std::atomic<int> sent {0}, looks {0};
	const auto refuse = [&](const string &wanted) {
		db.Watch([&, wanted](const string &method, const string &path, Between::Fault &fault) {
			looks += EndsIn(path, FETCH);
			fault = Answer(401, TOKEN_401);
			return method == wanted &&
			       (method == "DELETE" || EndsIn(path, "/transitions") || EndsIn(path, "/comment")) && ++sent;
		});
	};
	string change;
	SECTION("a delete") {
		refuse("DELETE");
		change = "DELETE FROM j.issues WHERE key = 'DEV-7'";
	}
	SECTION("a transition") {
		refuse("POST");
		change = "UPDATE j.issues SET status = {'name': 'Done'} WHERE key = 'DEV-3'";
	}
	SECTION("a comment") {
		refuse("POST");
		change = "INSERT INTO j.comments (issue_id, body) SELECT id, 'On its way' FROM t.issues WHERE key = 'SUP-1'";
	}
	CHECK_THAT(db.Error(change),
	           Is("Jira no longer accepts the login of secret 'acme'. Sign in again: CALL jira_login('acme'), then run "
	              "the transaction again. Of 1 change, 1 was skipped (not sent)" +
	              SEE));
	CHECK(sent == 2);
	CHECK(*db.token_requests == 1);
	CHECK_THAT(db.Log(), Is("skipped"));
}

TEST_CASE("the tokens of a long COMMIT end more than once", "[logincommit][again]") {
	CommitDb db;
	std::atomic<int> sent {0};
	db.Do("BEGIN");
	for (const string key : {"SUP-1", "SUP-2", "SUP-3"}) {
		db.Do("INSERT INTO j.comments (issue_id, body) SELECT id, 'On its way' FROM t.issues WHERE key = '" + key +
		      "'");
	}
	*db.token_requests = 0;
	db.Watch([&](const string &method, const string &path, Between::Fault &) {
		if (method == "POST" && EndsIn(path, "/comment") && sent++ % 2 == 0) { // each one, the first time
			LoginDb::EndTokens(sent);
		}
		return false;
	});
	CHECK_THAT(db.Error("COMMIT"), Is("no error"));
	CHECK(sent == 6);
	CHECK(*db.token_requests == 3);
	CHECK(db.One("SELECT count(*) FROM t.comments WHERE body = 'On its way'") == "3");
}

TEST_CASE("a gateway that does not say whose login it was (J-181)", "[logincommit][proof]") {
	CommitDb db;
	db.Control("/__mock/config", R"({"oauth": {"account_header": false}})");
	std::atomic<int> myself {0}, sent {0};
	std::atomic<bool> ends {GENERATE(false, true)};
	const int renewals = ends ? 1 : 0;
	db.Stage();
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		myself += EndsIn(path, "/myself");
		if (EndsIn(path, BULK) && ++sent == 2 && ends) {
			LoginDb::EndTokens(1);
		}
		return false;
	});
	CHECK_THAT(db.Error("COMMIT"), Is("no error"));
	CHECK_THAT(db.Log(), Is("applied, applied, applied"));
	CHECK(sent == 3 + renewals);
	CHECK(*db.token_requests == renewals);
	CHECK(myself == 4); // once at the start, and once for each request that changed something
}

TEST_CASE("an answer is lost, and then there is no token to look for it", "[logincommit][unknown]") {
	CommitDb db;
	db.Do("SET jira_max_retries = 0");
	std::atomic<int> sent {0};
	const bool made = GENERATE(false, true);
	db.Watch([&](const string &, const string &path, Between::Fault &fault) {
		if (path == TOKEN) {
			fault = Answer(503, "{}");
			return true;
		}
		if (!EndsIn(path, BULK)) {
			return false;
		}
		sent++;
		db.ForgetToken();
		fault.drop = true;
		fault.carried_out = made;
		return true;
	});
	const auto text = db.Error(CommitDb::Insert("Pump leaks"));
	CHECK_THAT(text, StartsWith("The outcome of 1 change is unknown (") &&
	                     ContainsSubstring("it could not be looked for: Atlassian gave no access token for secret "
	                                       "'acme' (HTTP 503)"));
	CHECK(sent == 1);
	CHECK_THAT(db.Log(), Is("unknown"));
	CHECK(db.Made("Pump leaks") == (made ? "1" : "0"));
}

TEST_CASE("a renewed token that a site echoes is not in the log of the COMMIT", "[logincommit][secret]") {
	CommitDb db;
	std::mutex lock;
	std::vector<string> tokens;
	std::atomic<int> sent {0};
	db.between->Change([&](const string &path, int, Between::Response &response) {
		std::lock_guard<std::mutex> guard(lock);
		if (path == TOKEN) {
			tokens = {TextIn(response.body, "access_token"), TextIn(response.body, "refresh_token")};
		} else if (EndsIn(path, BULK) && !tokens.empty()) {
			response.status = 400;
			response.set_content("{\"errorMessages\": [], \"errors\": {\"summary\": \"" + tokens[0] + " and " +
			                         tokens[1] + "\"}}",
			                     "application/json");
		}
	});
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (EndsIn(path, BULK) && sent++ == 0) {
			LoginDb::EndTokens(1);
		}
		return false;
	});
	const auto text = db.Error(CommitDb::Insert("Pump leaks"));
	db.between->Change(nullptr);
	REQUIRE(tokens.size() == 2);
	const auto log = db.One("SELECT string_agg(l::VARCHAR, ' ') FROM jira_last_commit() l");
	CHECK_THAT(log, ContainsSubstring("*** and ***"));
	for (auto &token : tokens) {
		REQUIRE(token.size() > 20);
		CHECK(log.find(token) == string::npos);
		CHECK(text.find(token) == string::npos);
	}
}

TEST_CASE("Ctrl-C while a change waits for its token", "[logincommit][interrupt]") {
	CommitDb db;
	db.Stage();
	std::atomic<int> sent {0};
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (EndsIn(path, BULK) && ++sent == 1) {
			db.ForgetToken();
		}
		if (path == TOKEN) {
			db.con.Interrupt();
			std::this_thread::sleep_for(milliseconds(200));
		}
		return false;
	});
	// DuckDB can notice the interrupt first, and has words of its own for it
	CHECK_THAT(db.Error("COMMIT"), Is("COMMIT was cancelled" + IN_THE_MIDDLE) || Is("Interrupted!"));
	CHECK_THAT(db.Log(), Is("applied, skipped, skipped"));
	CHECK(sent == 1);
	CHECK(*db.token_requests == 1);
	CHECK(db.stored->Look().login.tokens.refresh_token != db.login.tokens.refresh_token);
}

TEST_CASE("a login that cannot be a header is not sent", "[logincommit][header]") {
	CommitDb db;
	db.Do("CREATE SECRET pasted (TYPE jira, PROVIDER service_account, SITE '" + db.between->Url() +
	      "', API_TOKEN 'mock-service' || chr(10) || 'token')");
	const auto site = Get(db.con, "pasted");
	std::unique_ptr<SiteWriter> writer;
	In(db.con, [&](ClientContext &context) { writer.reset(new SiteWriter(context, site)); });
	const auto reply = writer->Write(CloudWriteApi(site->Base())->Delete("10001"), NEVER, GENERATE(false, true));
	CHECK(reply.kind == Reply::Kind::NOT_SENT);
	CHECK_THAT(reply.cause, Is("the login contains a line break or another control character"));
}

//! At each request of a COMMIT in turn the access token ends, in each way that it can.
TEST_CASE("a token that ends at any request of a COMMIT", "[logincommit][everywhere]") {
	enum class Way { REFUSED, KNOWN, REFUSED_AND_DOWN, KNOWN_AND_DOWN };
	const auto way = GENERATE(Way::REFUSED, Way::KNOWN, Way::REFUSED_AND_DOWN, Way::KNOWN_AND_DOWN);
	const bool down = way == Way::REFUSED_AND_DOWN || way == Way::KNOWN_AND_DOWN;
	CommitDb db;
	db.Do("SET jira_max_retries = 0");
	bool hit = true;
	int at = 0, hours = 0;
	for (; hit; at++) {
		CAPTURE(static_cast<int>(way), at);
		const auto name = "case " + std::to_string(at);
		db.Watch(nullptr);
		for (const string which : {" edited", " moved", " talked"}) {
			db.Do(CommitDb::Insert(name + which));
		}
		const auto id = [&](const string &which) {
			return " (SELECT id FROM t.issues WHERE summary = '" + name + " " + which + "')";
		};
		db.Do("BEGIN");
		db.Do(CommitDb::Insert(name + " new"));
		db.Do("UPDATE j.issues SET priority = {'name': 'Low'} WHERE id =" + id("edited"));
		db.Do("UPDATE j.issues SET status = {'name': 'Done'} WHERE id =" + id("moved"));
		db.Do("INSERT INTO j.comments (issue_id, body) SELECT" + id("talked") + ", '" + name + "'");
		db.Do("INSERT INTO j.uploads (issue_id, filename, content) SELECT" + id("talked") + ", '" + name + "', 'x'");
		std::atomic<int> requests {0}, writes {0}, refused {0};
		std::atomic<bool> met {false};
		hours++;
		db.Watch([&](const string &method, const string &path, Between::Fault &fault) {
			if (path == TOKEN) {
				fault = Answer(503, "{}");
				return down;
			}
			const bool write = method == "PUT" || EndsIn(path, BULK) || EndsIn(path, "/comment") ||
			                   (method == "POST" && EndsIn(path, "/attachments")) ||
			                   (method == "POST" && EndsIn(path, "/transitions"));
			writes += write;
			if (requests++ == at) {
				met = true;
				if (way == Way::REFUSED || way == Way::REFUSED_AND_DOWN) {
					LoginDb::EndTokens(hours);
					refused += write;
				} else {
					db.ForgetToken();
				}
			}
			return false;
		});
		const auto text = db.Error("COMMIT");
		hit = met;
		db.Watch(nullptr);
		CAPTURE(text);
		const std::vector<string> made = {
		    db.One("SELECT count(*) FROM t.issues WHERE summary = '" + name + " new'"),
		    db.One("SELECT count(*) FROM t.issues WHERE priority.name = 'Low' AND id =" + id("edited")),
		    db.One("SELECT count(*) FROM t.issues WHERE status.name = 'Done' AND id =" + id("moved")),
		    db.One("SELECT count(*) FROM t.comments WHERE body = '" + name + "'"),
		    db.One("SELECT len(regexp_extract_all(jira_mock('GET', '/__mock/attachments'), '\"" + name + "\"'))")};
		int applied = 0;
		for (int i = 0; i < 5; i++) {
			CAPTURE(i, made[i]);
			const auto status = db.One("SELECT status FROM jira_last_commit() WHERE seq = " + std::to_string(i + 1));
			// nothing was lost here, so nothing is unknown
			CHECK_THAT(status, Is(made[i] == "1" ? "applied" : "skipped"));
			CHECK((made[i] == "0" || made[i] == "1"));
			applied += made[i] == "1";
		}
		CHECK((applied == 5) == (text == "no error"));
		CHECK((applied == 5 || down));
		CHECK(writes == applied + refused); // none was sent twice
	}
	CHECK(at > 8);
}
