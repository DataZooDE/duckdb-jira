// A COMMIT from what is staged to jira_last_commit(): what is sent, what is not, and what the user is told when the
// answer is missing, the login dies, or he stops it. Every kind of change, though the statements for most come later.
// Against the mock: test/duckdb/run.sh.
#include "between.hpp"
#include "jira_write.hpp"
#include "site_db.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb_compat.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <thread>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::StartsWith;
using std::chrono::milliseconds;

namespace {

constexpr const char *BULK = "/rest/api/3/issue/bulk";
constexpr const char *SEARCH = "/rest/api/3/search/jql";
const string SEE = ". See jira_last_commit()";

SentField Field(const string &id, const string &json, FieldKind kind = FieldKind::TEXT) {
	SentField field;
	field.id = id;
	field.label = id == "summary" ? "Summary" : id == "issuetype" ? "Issue Type" : id;
	field.kind = kind;
	field.json = json;
	return field;
}

SentField Document(const string &id, const string &text) {
	return Field(id,
	             R"({"type":"doc","version":1,"content":[{"type":"paragraph","content":[{"type":"text","text":")" +
	                 text + R"("}]}]})",
	             FieldKind::RICH_TEXT);
}

StagedChange Insert(const string &summary, const string &type = "Task") {
	StagedChange c;
	c.op = ChangeOp::INSERT;
	c.table = "issues";
	c.summary = summary;
	c.seen.project_id = "10000";
	c.fields = {Field("project", R"({"id":"10000"})", FieldKind::PROJECT),
	            Field("issuetype", R"({"name":")" + type + "\"}", FieldKind::ISSUE_TYPE),
	            Field("summary", "\"" + summary + "\"")};
	return c;
}

string First(QueryResult &result) {
	if (result.HasError()) {
		FAIL(result.GetError());
	}
	for (auto &row : result) {
		return row.GetBaseValue(0).ToString();
	}
	return "no row";
}

struct WriteDb : Db {
	Between between {Env("JIRA_MOCK_URL")};

	WriteDb() {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		RegisterLastCommit(loader);
		Secret("j", "admin@example.com", "mock-token", between.Url());
		Do("ATTACH '' AS jw (TYPE jira, SECRET j, READ_ONLY false)");
	}

	//! What a statement does with its rows.
	static void Stage(Connection &con, const std::vector<StagedChange> &changes, const ProjectScope &projects = {}) {
		In(con, [&](ClientContext &context) {
			WriteTarget target {AttachedAs(context, "jw"), nullptr};
			target.attached.options.projects = projects;
			Staging staging(Catalog::GetCatalog(context, duckdb_compat::Ident("jw")), target);
			for (auto &change : changes) {
				if (staging.TakesMore(context)) {
					staging.Add(context, change);
				}
			}
			staging.Finish(context);
		});
	}
	void Begin(const std::vector<StagedChange> &changes) {
		Do("BEGIN");
		Stage(con, changes);
	}
	//! What COMMIT says; empty if it succeeds.
	static string Commit(Connection &con) {
		const auto result = con.Query("COMMIT");
		return result->HasError() ? result->GetErrorObject().RawMessage() : "";
	}
	string Commit() {
		return Commit(con);
	}
	//! "applied matched, skipped", one entry for each change; core_functions with its string_agg is not here.
	static string Log(Connection &con, const string &columns = "op, status, verification") {
		const auto result = con.Query("SELECT concat_ws(' ', " + columns + ") FROM jira_last_commit() ORDER BY seq");
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		string log;
		for (auto &row : *result) {
			log += (log.empty() ? "" : ", ") + row.GetBaseValue(0).ToString();
		}
		return log;
	}
	string Log(const string &columns = "op, status, verification") {
		return Log(con, columns);
	}
	//! An issue that exists, as a statement has read it.
	StagedChange Change(ChangeOp op, const string &key) {
		StagedChange c;
		c.op = op;
		c.table = op == ChangeOp::COMMENT ? "comments" : op == ChangeOp::WORKLOG ? "worklogs" : "issues";
		c.key = key;
		c.issue_id = One("SELECT id FROM jw.issues WHERE key = '" + key + "'");
		c.seen.project_id = One("SELECT project.id FROM jw.issues WHERE key = '" + key + "'");
		return c;
	}
	StagedChange Rename(const string &key, const string &summary) {
		auto c = Change(ChangeOp::UPDATE, key);
		c.fields = {Field("summary", "\"" + summary + "\"")};
		return c;
	}
	void Forget() {
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
	int Count(const string &summary) {
		return std::stoi(One("SELECT count(*) FROM jw.issues WHERE summary = '" + summary + "'"));
	}
};

//! Presses Ctrl-C as soon as the mock has got `n` requests for a path, and again later if wanted.
class Interrupter {
public:
	Interrupter(WriteDb &db, const string &path, int n, milliseconds after = milliseconds(100), int times = 1)
	    : thread([&db, path, n, after, times] {
		      Connection other(db.db);
		      const auto asked = [&] {
			      const auto log = First(*other.Query("SELECT jira_mock('GET', '/__mock/requests')"));
			      int seen = 0;
			      for (auto at = log.find("\"" + path + "\""); at != string::npos;
				       at = log.find("\"" + path + "\"", at + 1)) {
				      seen++;
			      }
			      return seen;
		      };
		      for (int i = 0; i < 200 && asked() < n; i++) {
			      std::this_thread::sleep_for(milliseconds(25));
		      }
		      for (int i = 0; i < times; i++) {
			      std::this_thread::sleep_for(after);
			      db.con.Interrupt();
		      }
	      }) {
	}
	~Interrupter() {
		thread.join();
	}

private:
	std::thread thread;
};

//! DuckDB may see the interrupt first: then it says so in its own words, though it waits for the COMMIT. What the log
//! says must be right all the same.
bool Said(const string &text, const string &expected) {
	INFO(text);
	return text == "Interrupted!" || text == expected;
}

double Seconds(const std::function<void()> &what) {
	const auto start = std::chrono::steady_clock::now();
	what();
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

TEST_CASE("COMMIT sends what is staged, and the log says what came of it", "[commit]") {
	WriteDb db;
	db.Begin({Insert("Pump leaks"), Insert("Valve sticks", "Bug")});
	CHECK(db.Asked(BULK) == 0);
	CHECK(db.Log() == "");
	CHECK(db.Commit() == "");
	CHECK(db.Asked(BULK) == 1);
	CHECK(db.Count("Pump leaks") == 1);
	const auto host = db.between.Url().substr(7);
	CHECK(db.Log("seq, site, table_name, op, summary, status, verification, may_have_mailed, http_status") ==
	      "1 " + host +
	          " issues insert Pump leaks applied matched true 201, "
	          "2 " +
	          host + " issues insert Valve sticks applied matched true 201");
	CHECK(db.One("SELECT count(*) FROM jira_last_commit() c JOIN jw.issues i ON i.id = c.id AND i.key = c.key AND "
	             "i.summary = c.summary WHERE commit_id SIMILAR TO "
	             "'[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}'") == "2");
	CHECK(db.One("SELECT count(*) FROM jira_last_commit() WHERE error_message IS NULL AND error_detail IS NULL") ==
	      "2");
	CHECK(db.One("SELECT count(DISTINCT commit_id) FROM jira_last_commit()") == "1");
}

TEST_CASE("ROLLBACK sends nothing and leaves the log", "[commit]") {
	WriteDb db;
	db.Begin({Insert("Kept")});
	CHECK(db.Commit() == "");
	const auto kept = db.Log("commit_id, key");
	db.Forget();
	db.Begin({Insert("Dropped")});
	db.Do("ROLLBACK");
	CHECK(db.Asked(BULK) == 0);
	CHECK(db.Log("commit_id, key") == kept);
	db.Do("BEGIN");
	db.Do("SELECT count(*) FROM jw.issues");
	CHECK(db.Commit() == ""); // only read: the log stays too
	CHECK(db.Log("commit_id, key") == kept);
	db.Begin({}); // a statement that changed nothing
	db.Forget();
	CHECK(db.Commit() == "");
	CHECK(db.Log() == "");
	CHECK(db.Asked(MYSELF) == 0);
	CHECK(db.Count("Dropped") == 0);
}

TEST_CASE("every kind of change is sent as what it is", "[commit]") {
	WriteDb db;
	auto comment = db.Change(ChangeOp::COMMENT, "DEV-4");
	comment.fields = {Document("body", "Seal ordered")};
	auto worklog = db.Change(ChangeOp::WORKLOG, "DEV-4");
	worklog.fields = {Field("started", "\"2026-01-07T09:00:00.000+0000\"", FieldKind::TIMESTAMP),
	                  Field("timeSpentSeconds", "3600", FieldKind::NUMBER)};
	auto move = db.Change(ChangeOp::TRANSITION, "DEV-4");
	move.seen.status_id = db.One("SELECT status.id FROM jw.issues WHERE key = 'DEV-4'");
	move.seen.status_name = db.One("SELECT status.name FROM jw.issues WHERE key = 'DEV-4'");
	move.to_status_id = move.seen.status_id == "10012" ? "10011" : "10012";
	move.to_status_name = move.seen.status_id == "10012" ? "In Progress" : "Done";
	const auto last =
	    db.One("SELECT key FROM jw.issues i WHERE key LIKE 'DEV-%' AND NOT EXISTS (FROM jw.issues c WHERE "
		       "c.parent.key = i.key) ORDER BY id::BIGINT DESC LIMIT 1");
	db.Begin({db.Rename("DEV-4", "New seal"), move, comment, worklog, db.Change(ChangeOp::DELETE, last)});
	CHECK(db.Commit() == "");
	CHECK(db.Log("table_name, op, key, status, verification") ==
	      "issues update DEV-4 applied matched, issues transition DEV-4 applied matched, "
	      "comments insert DEV-4 applied matched, worklogs insert DEV-4 applied matched, issues delete " +
	          last + " applied");
	CHECK(db.One("SELECT summary || ' ' || status.id FROM jw.issues WHERE key = 'DEV-4'") ==
	      "New seal " + move.to_status_id);
	CHECK(db.One("SELECT count(*) FROM jw.issues WHERE key = '" + last + "'") == "0");
	// of the child, not of its issue
	CHECK(db.One("SELECT count(*) FROM jira_last_commit() WHERE table_name IN ('comments', 'worklogs') AND id IS NOT "
	             "NULL AND id <> '" +
	             comment.issue_id + "'") == "2");
}

TEST_CASE("the scans after it ask for what it changed", "[commit]") {
	WriteDb db;
	const auto rename = db.Rename("DEV-4", "New seal");
	db.Begin({rename, Insert("Pump leaks")});
	CHECK(db.Commit() == "");
	In(db.con, [&](ClientContext &context) {
		const auto recent = AttachedAs(context, "jw").site->Recent().Of(std::chrono::steady_clock::now());
		CHECK(recent.size() == 2);
		CHECK(std::count(recent.begin(), recent.end(), rename.issue_id) == 1);
	});
}

TEST_CASE("the scans after it ask for what is unknown too", "[commit][lost]") {
	WriteDb db;
	const auto touched = [&] {
		std::vector<std::string> recent;
		In(db.con, [&](ClientContext &context) {
			recent = AttachedAs(context, "jw").site->Recent().Of(std::chrono::steady_clock::now());
		});
		std::sort(recent.begin(), recent.end());
		return recent;
	};
	SECTION("a create that is there twice") {
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "drop": "after"}])");
		db.between.Change([](const string &path, int, Between::Response &response) {
			const auto at = response.body.find("\"commit\"");
			if (path != SEARCH || at == string::npos) {
				return;
			}
			const auto commit = response.body.substr(response.body.find('"', at + 8) + 1, 36);
			const string marker =
			    R"(","key":"DEV-1","fields":{},"properties":{"duckdb-jira":{"commit":")" + commit + R"(","row":1}}})";
			response.set_content(R"({"issues":[{"id":"900001)" + marker + R"(,{"id":"900002)" + marker +
			                         R"(],"isLast":true})",
			                     "application/json");
		});
		db.Begin({Insert("Twice")});
		CHECK_THAT(db.Commit(), StartsWith("Failed to commit: The outcome of 1 change is unknown ("));
		CHECK(touched() == std::vector<std::string> {"900001", "900002"});
	}
	SECTION("an edit that is not to be seen") {
		const auto rename = db.Rename("DEV-4", "Lost on the way");
		db.Faults(R"([{"path": "/rest/api/3/issue", "method": "PUT", "drop": "before"}])");
		db.Begin({rename});
		CHECK_THAT(db.Commit(), StartsWith("Failed to commit: The outcome of 1 change is unknown ("));
		CHECK(touched() == std::vector<std::string> {rename.issue_id});
	}
	CHECK(db.Log("status") == "unknown");
}

TEST_CASE("a create whose answer is lost is sent once and found by its marker", "[commit][lost]") {
	WriteDb db;
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "drop": "after"}])");
	db.Begin({Insert("Lost one"), Insert("Lost two")});
	CHECK(db.Commit() == "");
	CHECK(db.Asked(BULK) == 1);
	CHECK(db.Log("summary, status, verification") == "Lost one applied matched, Lost two applied matched");
	CHECK(db.One("SELECT count(*) FROM jira_last_commit() c JOIN jw.issues i ON i.key = c.key AND i.summary = "
	             "c.summary") == "2");
	CHECK(db.Count("Lost one") == 1);
}

TEST_CASE("what Jira rejects fails the COMMIT, and the rest stays", "[commit]") {
	WriteDb db;
	db.Begin({Insert("Good"), Insert("Bad", "Defect"), Insert("Good too")});
	CHECK(db.Commit() == "Failed to commit: Jira rejected 1 of 3 changes; 2 were applied and stay applied (Jira has no "
	                     "rollback). First rejected: insert of row 2 ('Bad'): Issue Type: Specify a valid issue type" +
	                         SEE);
	CHECK(db.Log("status, error_message") == "applied, rejected Issue Type: Specify a valid issue type, applied");
	CHECK(db.Count("Good too") == 1);
	db.Begin({Insert("Next")}); // the connection goes on, and nothing of the failed one is left
	CHECK(db.Commit() == "");
	CHECK(db.Log("summary, status") == "Next applied");
	CHECK(db.Count("Good") == 1);
}

TEST_CASE("a value that Jira stored differently", "[commit]") {
	WriteDb db;
	const bool strict = GENERATE(false, true);
	const auto rename = db.Rename("DEV-4", "Sent");
	db.Begin({rename});
	db.Do(string("SET jira_strict_writes = ") + (strict ? "true" : "false")); // read at COMMIT
	db.between.Change([](const string &path, int, Between::Response &response) {
		if (path == "/rest/api/3/issue/" + path.substr(path.rfind('/') + 1) && response.status == 200) {
			const auto at = response.body.find("\"Sent\"");
			if (at != string::npos) {
				response.body.replace(at, 6, "\"Kept\"");
			}
		}
	});
	const auto text = db.Commit();
	CHECK(db.Log() == "update applied different");
	CHECK(text == (strict ? "Failed to commit: Jira stored 1 of 1 changes differently than sent; it stays applied, do "
	                        "not run it again" +
	                            SEE
	                      : ""));
}

TEST_CASE("a dead login", "[commit][login]") {
	WriteDb db;
	const auto rename = db.Rename("DEV-4", "Never");
	SECTION("before anything is sent") {
		db.Begin({rename, Insert("Never")});
		db.Faults(R"([{"path": "/rest/api/3/myself", "revoke": true}])");
		CHECK(db.Commit() == "Failed to commit: Jira did not accept the login of secret 'j', so nothing was sent. "
		                     "Check its EMAIL and API_TOKEN, then run the transaction again. Of 2 "
		                     "changes, 2 were skipped (not sent)" +
		                         SEE);
		CHECK(db.Log("status, http_status") == "skipped, skipped");
	}
	SECTION("on the way") {
		db.Begin({Insert("Sent"), rename});
		db.Faults(R"([{"path": "/rest/api/3/issue/bulkfetch", "revoke": true}])");
		const auto text = db.Commit();
		CHECK(text ==
		      "Failed to commit: Jira no longer accepts the login of secret 'j'. Check its EMAIL and API_TOKEN, then "
		      "send only the skipped changes again. Of 2 changes, 1 was applied and stays applied (Jira has no "
		      "rollback) and 1 was skipped (not sent)" +
		          SEE);
		CHECK(db.Log("status") == "applied, skipped");
	}
	CHECK(db.Asked("/rest/api/3/issue/" + rename.issue_id) == 0);
}

TEST_CASE("nothing can be sent", "[commit]") {
	WriteDb db;
	db.Begin({Insert("a"), Insert("b")});
	db.Forget();
	db.Do("SET enable_external_access = false");
	CHECK(db.Commit() == "Failed to commit: COMMIT could not reach Jira, so nothing was sent: Jira cannot be reached: "
	                     "enable_external_access is false in this session. Of 2 changes, 2 were skipped (not sent)" +
	                         SEE);
	CHECK(db.Log("status") == "skipped, skipped");
	CHECK(db.One("SELECT count(commit_id) FROM jira_last_commit()") == "2");
	CHECK(db.Asked(MYSELF) == 0);
}

TEST_CASE("a question that cannot be asked is a question without an answer", "[commit]") {
	WriteDb db;
	db.Begin({Insert("Plain")});
	REQUIRE(db.Commit() == "");
	const auto key = db.One("SELECT key FROM jira_last_commit()");
	auto describe = db.Change(ChangeOp::UPDATE, key);
	describe.fields = {Document("description", "Described")};
	describe.seen.rich_text["description"] = "null";
	describe.seen.project_id = "DEV"; // no request is built with it: may its edits be silent?
	db.Begin({describe, Insert("After")});
	CHECK(db.Commit() == "");
	CHECK(db.Log("op, status") == "update applied, insert applied");
	CHECK(db.One("SELECT description FROM jw.issues WHERE key = '" + key + "'") == "Described");
}

TEST_CASE("the login of the statements is the one that sends", "[commit][login]") {
	WriteDb db;
	db.Begin({Insert("Staged before")});
	SECTION("its secret is dropped") {
		db.Do("DROP SECRET j");
		CHECK(db.Commit() == "");
		db.Secret("j", "admin@example.com", "mock-token", db.between.Url());
		CHECK(db.Count("Staged before") == 1);
	}
	SECTION("another one is an error, and nothing is sent") {
		db.Secret("j", "admin@example.com", "a new token", db.between.Url());
		db.Forget();
		CHECK(ErrorOf(db.con,
		              [&](ClientContext &context) {
			              const WriteTarget target {AttachedAs(context, "jw"), nullptr};
			              Staging staging(Catalog::GetCatalog(context, duckdb_compat::Ident("jw")), target);
			              staging.Add(context, Insert("Staged after"));
		              }) ==
		      "jira: secret 'j' holds another login than when this transaction staged its first change, and a COMMIT "
		      "sends with one. ROLLBACK, then run the statements again");
		db.Do("ROLLBACK"); // SQL has to: an error of a statement ends its transaction
		CHECK(db.Asked(BULK) == 0);
	}
}

TEST_CASE("the settings of the moment of COMMIT", "[commit]") {
	WriteDb db;
	db.Begin({Insert("Busy")});
	db.Do("SET jira_max_retries = 0");
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "times": 3}])");
	CHECK_THAT(db.Commit(), StartsWith("Failed to commit: "));
	CHECK(db.Asked(BULK) == 1);
	CHECK(db.Log("status") == "skipped");
}

TEST_CASE("an issue that left PROJECTS is not changed", "[commit]") {
	WriteDb db;
	const auto moved = db.Rename("DEV-4", "Out of reach");
	db.Do("BEGIN");
	db.Stage(db.con, {moved}, {{"10001"}, {"SUP"}});
	CHECK_THAT(db.Commit(), ContainsSubstring("not sent"));
	CHECK(db.Asked("/rest/api/3/issue/" + moved.issue_id) == 0);
}

// ---- Ctrl-C

TEST_CASE("cancelled between two requests", "[commit][cancel]") {
	WriteDb db;
	const auto second = db.Rename("DEV-4", "Never");
	db.Forget();
	db.Begin({Insert("Sent"), second});
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "delay_ms": 800}])");
	string text;
	{
		const Interrupter interrupt(db, BULK, 1);
		text = db.Commit();
	}
	CHECK(
	    Said(text, "Failed to commit: COMMIT was cancelled. Of 2 changes, 1 was applied and stays applied (Jira has no "
		           "rollback) and 1 was skipped (not sent)" +
		               SEE));
	CHECK(db.Log("status") == "applied, skipped");
	CHECK(db.Asked("/rest/api/3/issue/" + second.issue_id) == 0);
	CHECK(db.One("SELECT 42") == "42"); // the interrupt is used up
}

TEST_CASE("cancelled in a pause that Jira asked for", "[commit][cancel]") {
	WriteDb db;
	db.Begin({Insert("Waits")});
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "status": 429, "headers": {"Retry-After": "20"}}])");
	string text;
	const auto took = Seconds([&] {
		const Interrupter interrupt(db, BULK, 1, milliseconds(400));
		text = db.Commit();
	});
	CHECK(Said(text, "Failed to commit: COMMIT was cancelled. Of 1 change, 1 was skipped (not sent)" + SEE));
	CHECK(took < 5);
	CHECK(db.Asked(BULK) == 1);
}

TEST_CASE("cancelled in the pause before a delete is looked at again", "[commit][cancel]") {
	WriteDb db;
	const auto gone = db.Change(ChangeOp::DELETE, "DEV-20");
	const auto path = "/rest/api/3/issue/" + gone.issue_id;
	db.Begin({gone});
	db.Faults(
	    R"([{"path": "/rest/api/3/issue", "method": "DELETE", "status": 429, "headers": {"Retry-After": "20"}}])");
	string text;
	const auto took = Seconds([&] {
		const Interrupter interrupt(db, path, 1, milliseconds(400));
		text = db.Commit();
	});
	CHECK(Said(text, "Failed to commit: COMMIT was cancelled. Of 1 change, 1 was skipped (not sent)" + SEE));
	CHECK(took < 5);
	CHECK(db.Log("status") == "skipped");
	CHECK(db.Asked(path) == 1);
}

TEST_CASE("after a cancel a lost change is still looked for", "[commit][cancel][lost]") {
	WriteDb db;
	SECTION("until it is found") {
		db.Do("SELECT jira_mock('POST', '/__mock/config', '{\"index_lag\": 4}')");
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "drop": "after"}])");
		db.Begin({Insert("Lost")});
		string text;
		{
			const Interrupter interrupt(db, SEARCH, 1);
			text = db.Commit();
		}
		CHECK(Said(text, ""));
		CHECK(db.Log("status") == "applied");
		CHECK(db.Asked(SEARCH) > 1);
	}
	SECTION("a second Ctrl-C ends it") {
		db.Do("SELECT jira_mock('POST', '/__mock/config', '{\"index_lag\": 60}')");
		db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "drop": "after"}])");
		db.Begin({Insert("Lost")});
		string text;
		const auto took = Seconds([&] {
			const Interrupter interrupt(db, SEARCH, 1, milliseconds(1500), 2);
			text = db.Commit();
		});
		if (text != "Interrupted!") {
			CHECK_THAT(text, StartsWith("Failed to commit: The outcome of 1 change is unknown ("));
			CHECK_THAT(text, ContainsSubstring(
			                     " It may exist in Jira: do not run it again before you have looked for commit "));
		}
		CHECK(db.Log("status, key") == "unknown");
		CHECK(took < 15);
	}
	CHECK(db.Asked(BULK) == 1);
}

#if DATAZOO_HTTP_DUCKDB_2
TEST_CASE("the time limit of a statement stops the COMMIT, but not the looking", "[commit][cancel][lost]") {
	WriteDb db;
	db.Do("SELECT jira_mock('POST', '/__mock/config', '{\"index_lag\": 4}')");
	const auto rename = db.Rename("DEV-4", "Never");
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "delay_ms": 2000, "drop": "after"}])"); // over when it is lost
	db.Begin({Insert("Lost"), rename});
	db.Do("SET max_execution_time = 1500");
	db.Commit(); // DuckDB may put its own error in front
	db.Do("RESET max_execution_time");
	CHECK(db.Log("status") == "applied, skipped");
	CHECK(db.Asked(BULK) == 1);
	CHECK(db.Asked(SEARCH) > 1);
}
#endif

TEST_CASE("looking for a lost change ends after its 30 s, though Jira does not answer", "[commit][lost]") {
	WriteDb db;
	db.Faults(R"([{"path": "/rest/api/3/issue/bulk", "drop": "after"},
	              {"path": "/rest/api/3/search/jql", "delay_ms": 50000, "times": 5}])");
	db.Begin({Insert("Lost")});
	string text;
	const auto took = Seconds([&] { text = db.Commit(); });
	CHECK_THAT(text, StartsWith("Failed to commit: The outcome of 1 change is unknown ("));
	CHECK(took > 25);
	CHECK(took < 40);
}

// ---- two at once

TEST_CASE("two connections", "[commit][threads]") {
	WriteDb db;
	Connection other(db.db);
	db.Do("BEGIN");
	REQUIRE_FALSE(other.Query("BEGIN")->HasError());
	WriteDb::Stage(db.con, {Insert("Mine")});
	WriteDb::Stage(other, {Insert("Theirs"), Insert("Theirs too")});
	string mine, theirs;
	std::thread thread([&] { theirs = WriteDb::Commit(other); });
	mine = db.Commit();
	thread.join();
	CHECK(mine == "");
	CHECK(theirs == "");
	CHECK(db.Log("seq, summary, status") == "1 Mine applied");
	CHECK(WriteDb::Log(other, "seq, summary, status") == "1 Theirs applied, 2 Theirs too applied");
	CHECK(db.Asked(BULK) == 2);
	Connection third(db.db);
	CHECK(WriteDb::Log(third) == "");
}

TEST_CASE("a connection that closes sends nothing", "[commit]") {
	WriteDb db;
	{
		Connection other(db.db);
		REQUIRE_FALSE(other.Query("BEGIN")->HasError());
		WriteDb::Stage(other, {Insert("Forgotten")});
	}
	CHECK(db.Asked(BULK) == 0);
	CHECK(db.Count("Forgotten") == 0);
}

// ---- limits

TEST_CASE("the limits count all statements of the transaction", "[commit][limits]") {
	WriteDb db;
	db.Do("SET jira_max_write_rows = 3");
	db.Begin({Insert("a"), Insert("b")});
	CHECK(ErrorOf(db.con,
	              [&](ClientContext &context) {
		              const WriteTarget target {AttachedAs(context, "jw"), nullptr};
		              Staging staging(Catalog::GetCatalog(context, duckdb_compat::Ident("jw")), target);
		              int taken = 0;
		              for (int i = 0; i < 4; i++) {
			              if (staging.TakesMore(context)) {
				              staging.Add(context, Insert("c"));
				              taken++;
			              }
		              }
		              CHECK(taken == 1);
		              staging.Finish(context);
	              }) ==
	      "This transaction would send 6 changes to Jira; jira_max_write_rows allows 3. Narrow the statement, or SET "
	      "jira_max_write_rows = 6");
	db.con.Query("ROLLBACK");
	CHECK(db.Asked(BULK) == 0);
}

TEST_CASE("at most 256 MB of values", "[commit][limits]") {
	WriteDb db;
	auto large = Insert("large");
	large.fields.push_back(Field("description", string(idx_t(200) << 20, 'x')));
	db.Begin({large});
	CHECK(ErrorOf(db.con, [&](ClientContext &context) {
		      const WriteTarget target {AttachedAs(context, "jw"), nullptr};
		      Staging staging(Catalog::GetCatalog(context, duckdb_compat::Ident("jw")), target);
		      staging.Add(context, large);
	      }) == "This transaction would send more than 256 MB of values to Jira: COMMIT it in parts");
	db.con.Query("ROLLBACK");
	CHECK(db.Asked(BULK) == 0);
}
