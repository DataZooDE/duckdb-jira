// UPDATE and DELETE from the statement to the COMMIT, as a user runs them; and the look at the issues before they are
// staged, when Jira's answer cannot be used. Against the mock: test/duckdb/run.sh.
#include "between.hpp"
#include "core_functions_extension.hpp"
#include "site_db.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>

using Catch::Matchers::ContainsSubstring;

namespace {

constexpr const char *BULKFETCH = "/rest/api/3/issue/bulkfetch";
const string AGAIN = "Nothing was staged: run the statement again";

struct ChangeDb : Db {
	Between between {Env("JIRA_MOCK_URL")};

	ChangeDb() {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		RegisterLastCommit(loader);
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core); // lists and structs
		Secret("j", "admin@example.com", "mock-token", between.Url());
		Do("ATTACH '' AS jd (TYPE jira, SECRET j, READ_ONLY false, ALLOW_DELETE true)");
		Do("ATTACH '' AS sup (TYPE jira, SECRET j, READ_ONLY false, PROJECTS ['SUP'])");
		Do("ATTACH '' AS docs (TYPE jira, SECRET j, READ_ONLY false, RICH_TEXT 'adf')");
	}
	string Id(const string &key) {
		return One("SELECT id FROM jd.issues WHERE key = '" + key + "'");
	}
	void Jira(const string &change) {
		Do("SELECT jira_mock('POST', '/__mock/change', '" + change + "')");
	}
	string Error(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetErrorObject().RawMessage() : "no error";
	}
	string Log() {
		const auto result = con.Query("SELECT op || ' ' || key || ' ' || status FROM jira_last_commit() ORDER BY seq");
		string log;
		for (auto &row : *result) {
			log += (log.empty() ? "" : ", ") + row.GetBaseValue(0).ToString();
		}
		return log;
	}
	//! How often an issue was sent something.
	int Sent(const string &id) {
		return Asked("/rest/api/3/issue/" + id);
	}
};

} // namespace

TEST_CASE("an UPDATE and a DELETE reach Jira at COMMIT and not before", "[commit][change]") {
	ChangeDb db;
	const auto four = db.Id("DEV-6"), five = db.Id("DEV-7");
	const auto commit = GENERATE(true, false);
	db.Do("BEGIN");
	CHECK(db.One("UPDATE jd.issues SET summary = 'New', description = 'Text', assignee = {'name': 'Priya Raman'} "
	             "WHERE key = 'DEV-6'") == "1");
	CHECK(db.One("DELETE FROM jd.issues WHERE key = 'DEV-7'") == "1");
	CHECK((db.Sent(four) == 0 && db.Sent(five) == 0));
	db.Do(commit ? "COMMIT" : "ROLLBACK");
	CHECK((db.Sent(four) == (commit ? 1 : 0) && db.Sent(five) == (commit ? 1 : 0)));
	CHECK(db.Log() == (commit ? "update DEV-6 applied, delete DEV-7 applied" : ""));
	CHECK(db.One("SELECT count(*) FROM jd.issues WHERE key = 'DEV-7' OR summary = 'New'") == "1");
}

TEST_CASE("the issues of a statement are looked at once more before they are staged", "[commit][change]") {
	ChangeDb db;
	const auto id = db.Id("SUP-8");
	const string update = "UPDATE sup.issues SET due_date = NULL WHERE key = 'SUP-8'";
	const string remove = "DELETE FROM jd.issues WHERE key = 'SUP-8'";
	const auto meanwhile = [&](const string &what) { // after the scan, which is the first to ask for the issue
		db.Faults(R"([{"path": "/rest/api/3/issue/bulkfetch", "method": "POST", "skip": 1, "do": )" + what + "}]");
	};
	const string gone =
	    " issues: issue " + id + " was deleted while this statement ran, or secret 'j' may no longer see it. ";
	SECTION("moved") {
		meanwhile(R"({"move": "SUP-8", "to": "HR"})");
		CHECK_THAT(db.Error(update), ContainsSubstring(" was moved to another project while this statement ran, and "
		                                               "'sup' is limited by PROJECTS. " +
		                                               AGAIN));
	}
	SECTION("deleted") {
		meanwhile(R"({"delete": "SUP-8"})");
		CHECK(db.Error(update) == "UPDATE" + gone + AGAIN);
	}
	SECTION("deleted before the DELETE") {
		meanwhile(R"({"delete": "SUP-8"})");
		CHECK(db.Error(remove) == "DELETE" + gone + AGAIN);
	}
	SECTION("changed before the DELETE") {
		meanwhile(R"({"edit": "SUP-8", "fields": {"labels": ["x"]}})");
		CHECK(db.Error(remove) == "DELETE issues: SUP-8 was changed while this statement ran. " + AGAIN);
	}
	SECTION("changed before an UPDATE of something else") {
		meanwhile(R"({"edit": "SUP-8", "fields": {"labels": ["x"]}})");
		CHECK(db.Error(update) == "no error");
		CHECK(db.Log() == "update SUP-8 applied");
		return;
	}
	CHECK(db.Sent(id) == 0);
	CHECK(db.Log() == "");
}

TEST_CASE("an answer to the look that cannot be used stages nothing", "[commit][change]") {
	ChangeDb db;
	const auto id = db.Id("DEV-6");
	std::atomic<int> looks {0};
	const auto answer = [&](const std::function<void(Between::Response &)> &change) {
		db.between.Change([&looks, change](const string &path, int, Between::Response &response) {
			if (path == BULKFETCH && looks++ == 1) { // the first is the scan
				change(response);
			}
		});
	};
	const string remove = "DELETE FROM jd.issues WHERE key = 'DEV-6'";
	string expected;
	SECTION("of somebody else") {
		answer([](Between::Response &response) {
			response.headers.erase("X-AACCOUNTID");
			response.set_header("X-AACCOUNTID", "712020:a0000002");
		});
		expected = "Jira answered as another user than the one of secret 'j'";
	}
	SECTION("without the project") {
		answer([](Between::Response &response) {
			const auto at = response.body.find("\"project\"");
			if (at != string::npos) {
				response.body.replace(at, 9, "\"projekt\"");
			}
		});
		expected = "project";
	}
	SECTION("a page of a proxy") {
		answer([](Between::Response &response) { response.set_content("<html>Sign in</html>", "text/html"); });
		expected = "Jira";
	}
	CHECK_THAT(db.Error(remove), ContainsSubstring(expected));
	CHECK(looks == 2);
	CHECK(db.Sent(id) == 0);
	CHECK(db.Log() == "");
}

TEST_CASE("rich text is compared with what the statement read", "[commit][change]") {
	ChangeDb db;
	const string list = R"({"type":"doc","version":1,"content":[{"type":"bulletList","content":[{"type":"listItem",)"
	                    R"("content":[{"type":"paragraph","content":[{"type":"text","text":"one"}]}]}]}]})";
	const string update = "UPDATE jd.issues SET description = 'plain' WHERE key = 'DEV-6'";
	const string mine = "UPDATE issues.description: the text of DEV-6 ";
	SECTION("formatted") {
		db.Jira(R"({"edit": "DEV-6", "fields": {"description": )" + list + "}}");
		CHECK(db.Error(update) == mine + "has formatting (lists, links, mentions, ...) that plain text would delete. "
		                                 "Nothing was staged. Attach with RICH_TEXT 'adf' to write the document, or "
		                                 "SET jira_overwrite_formatting = true");
		CHECK(db.Error("UPDATE jd.issues SET description = NULL WHERE key = 'DEV-6'") == "no error");
	}
	SECTION("changed while the statement ran") {
		const string catalog = GENERATE("jd", "docs");
		db.Faults(R"([{"path": "/rest/api/3/issue/bulkfetch", "method": "POST", "skip": 1, "do": )"
		          R"({"edit": "DEV-6", "fields": {"description": )" +
		          list + "}}}]");
		CHECK(db.Error("UPDATE " + catalog + ".issues SET description = NULL WHERE key = 'DEV-6'") ==
		      mine + "was changed while this statement ran. " + AGAIN);
	}
	SECTION("changed before COMMIT") {
		db.Do("BEGIN");
		db.Do(update);
		db.Jira(R"({"edit": "DEV-6", "fields": {"description": )" + list + "}}");
		CHECK_THAT(db.Error("COMMIT"), ContainsSubstring("1 of 1 changes was not sent"));
		CHECK(db.One("SELECT description FROM jd.issues WHERE key = 'DEV-6'") != "plain");
	}
}

TEST_CASE("a lost answer to an edit or a delete is not reported as either", "[commit][change][lost]") {
	ChangeDb db;
	const string sql = GENERATE("UPDATE jd.issues SET summary = 'New' WHERE key = 'DEV-6'",
	                            "DELETE FROM jd.issues WHERE key = 'DEV-6'");
	const string method = sql[0] == 'U' ? "PUT" : "DELETE", id = db.Id("DEV-6");
	const bool made = GENERATE(true, false);
	db.Faults(R"([{"path": "/rest/api/3/issue/)" + id + R"(", "method": ")" + method + R"(", "drop": ")" +
	          (made ? "after" : "before") + "\"}]");
	const auto text = db.Error(sql), log = db.Log();
	INFO(method << (made ? " made: " : " not made: ") << text << " / " << log);
	CHECK(db.Sent(id) == 1); // never sent again
	if (text == "no error") {
		CHECK(made);
		CHECK_THAT(log, ContainsSubstring("applied"));
	} else if (log.find("unknown") != string::npos) {
		CHECK_THAT(text, ContainsSubstring("unknown"));
	} else {
		CHECK_FALSE(made);
	}
}

TEST_CASE("what is refused before anything is asked", "[commit][change]") {
	ChangeDb db;
	db.Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	db.Do(string("PRAGMA ") + GENERATE("enable", "disable") + "_optimizer");
	const string whole =
	    "DELETE without WHERE would delete every issue you can see, and Jira cannot restore them; write "
	    "WHERE true if you mean that";
	for (auto sql : {"DELETE FROM jd.issues", "TRUNCATE jd.issues", "EXPLAIN DELETE FROM jd.issues",
	                 "PREPARE d AS DELETE FROM jd.issues", "DELETE FROM jd.issues USING (SELECT 1 AS i) t",
	                 "DELETE FROM jd.issues USING (SELECT * FROM (SELECT 1 AS i) WHERE i = 1) t"}) {
		INFO(sql);
		CHECK(db.Error(sql) == whole);
	}
	for (auto sql : {"UPDATE jd.issues SET summary = 'x' WHERE key = 'DEV-6' RETURNING *",
	                 "DELETE FROM jd.issues WHERE key = 'DEV-6' RETURNING rowid"}) {
		INFO(sql);
		CHECK(db.Error(sql) == "RETURNING is not supported on Jira. After COMMIT see jira_last_commit()");
	}
	CHECK_THAT(
	    db.Error("DELETE FROM sup.issues WHERE key = 'SUP-8'"),
	    ContainsSubstring("'sup' does not allow deletes. To delete issues, attach the site once more: ATTACH '"));
	CHECK(db.Asked(BULKFETCH) == 0);
}

TEST_CASE("an issue that a join brings twice", "[commit][change]") {
	ChangeDb db;
	db.Do("CREATE TABLE twice AS SELECT i FROM (VALUES (1), (2)) t(i)");
	CHECK(db.Error("UPDATE jd.issues SET story_points = i FROM twice WHERE key IN ('DEV-6', 'DEV-7')")
	          .find("UPDATE would change DEV-") == 0);
	CHECK(db.One("DELETE FROM jd.issues USING twice WHERE key IN ('DEV-6', 'DEV-7')") == "2");
	CHECK(db.Log().find("delete DEV-6 applied") != string::npos);
}

TEST_CASE("a new status is staged only with a way that Jira named", "[commit][change][transition]") {
	ChangeDb db;
	db.Do("INSERT INTO sup.issues (project, issue_type, summary) VALUES ({'key': 'SUP'}, {'name': 'Bug'}, 'Moves')");
	const auto id = db.One("SELECT id FROM jira_last_commit()"), key = db.One("SELECT key FROM jira_last_commit()");
	const auto screens = "/rest/api/3/issue/" + id + "/transitions";
	const string update = "UPDATE sup.issues SET status = {'name': 'In Progress'} WHERE id = " + id;
	std::atomic<int> looks {0}, asked {0};
	std::function<void(Between::Response &)> look = [](Between::Response &) {}, screen = look;
	db.between.Change([&](const string &path, int, Between::Response &response) {
		if (path == BULKFETCH && looks++ == 1) { // the first is the scan
			look(response);
		} else if (path == screens) {
			asked++;
			screen(response);
		}
	});
	const auto needs_screen = [&] {
		db.Do(R"(SELECT jira_mock('POST', '/__mock/config', '{"required_in_transition": {"21": ["summary"]}}'))");
	};
	const auto rename = [](const string &from, const string &to) {
		return [from, to](Between::Response &response) {
			const auto at = response.body.find(from);
			if (at != string::npos) {
				response.body.replace(at, from.size(), to);
			}
		};
	};
	string expected;
	int screens_asked = 0, reads = 2;
	SECTION("the issue came without its transitions") {
		look = rename("\"transitions\"", "\"transitionen\"");
		expected = "transitions";
	}
	SECTION("the screen cannot be read") {
		needs_screen();
		screen = [](Between::Response &response) {
			response.set_content("{}", "application/json");
		};
		expected = "transitions";
		screens_asked = 1;
	}
	SECTION("the way is gone when its screen is read") {
		needs_screen();
		screen = rename("\"id\":\"21\"", "\"id\":\"99\"");
		expected = "UPDATE issues.status: the transitions of " + key + " changed while this statement ran. " + AGAIN;
		screens_asked = 1;
	}
	SECTION("the issue comes without the required field, as Jira leaves out one that is not on its screens") {
		db.Do(R"(SELECT jira_mock('POST', '/__mock/config', '{"required_in_transition": {"21": ["duedate"]}}'))");
		db.between.Change([&](const string &path, int, Between::Response &response) {
			if (path == BULKFETCH) {
				looks++;
				rename("\"duedate\":null", "\"left_out\":null")(response);
			} else if (path == screens) {
				asked++;
			}
		});
		expected = "Due";
		screens_asked = 1;
		reads = 3;
	}
	SECTION("the screen came for somebody else") {
		needs_screen();
		screen = [](Between::Response &response) {
			response.headers.erase("X-AACCOUNTID");
			response.set_header("X-AACCOUNTID", "712020:a0000002");
		};
		expected = "Jira answered as another user than the one of secret 'j'";
		screens_asked = 1;
		reads = 3; // whether the issue has the required field; then /myself settles who answered
	}
	CHECK_THAT(db.Error(update), ContainsSubstring(expected));
	CHECK(looks == reads);
	CHECK(asked == screens_asked); // the POST of a transition would count too
	CHECK(db.Log() == "insert " + key + " applied");
	CHECK(db.One("SELECT status.name FROM jd.issues WHERE id = " + id) == "To Do");
	db.Do("SELECT jira_mock('POST', '/__mock/reset')");
}

TEST_CASE("a transition goes out at COMMIT and not before", "[commit][change][transition]") {
	ChangeDb db;
	db.Do("INSERT INTO sup.issues (project, issue_type, summary) VALUES ({'key': 'SUP'}, {'name': 'Task'}, 'Moves')");
	const auto id = db.One("SELECT id FROM jira_last_commit()");
	const auto path = "/rest/api/3/issue/" + id + "/transitions";
	const auto commit = GENERATE(true, false);
	db.Do("BEGIN");
	CHECK(db.One("UPDATE sup.issues SET status = {'name': 'Done'} WHERE id = " + id) == "1");
	CHECK(db.Asked(path) == 0);
	db.Do(commit ? "COMMIT" : "ROLLBACK");
	CHECK(db.Asked(path) == (commit ? 1 : 0));
	CHECK(db.One("SELECT status.name FROM jd.issues WHERE id = " + id) == (commit ? "Done" : "To Do"));
}
