// A COMMIT with every kind of change, and a fault at each of its requests: what jira_last_commit() says is what
// happened in Jira, nothing is made twice, and what nobody can know is called unknown. Against the mock:
// test/duckdb/run.sh.
#include "between.hpp"
#include "core_functions_extension.hpp"
#include "site_db.hpp"

#include <atomic>
#include <map>
#include <set>
#include <thread>

namespace {

using Fault = Between::Fault;

struct FaultKind {
	const char *name;
	Fault fault;
	bool interrupts;  //!< Ctrl-C right before the request
	bool passes;      //!< the request itself goes well
	int retries;      //!< jira_max_retries
	bool only_writes; //!< elsewhere it is the same as another one
};

const std::vector<FaultKind> &Kinds() {
	const string refusal = R"({"errorMessages":["Mock fault"],"errors":{}})", page = "<html>Sign in</html>";
	static const std::vector<FaultKind> kinds {
	    {"lost before", {false, true}, false, false, 0, false},
	    {"lost after", {true, true}, false, false, 0, false},
	    {"401", {false, false, 401, refusal}, false, false, 0, false},
	    {"403", {false, false, 403, refusal}, false, false, 0, false},
	    {"429", {false, false, 429, refusal, "application/json", "1"}, false, false, 0, false},
	    {"429 and again", {false, false, 429, refusal, "application/json", "0"}, false, false, 2, false},
	    {"500", {false, false, 500, refusal}, false, false, 0, false},
	    {"500 though made", {true, false, 500, refusal}, false, false, 0, true},
	    {"a page", {false, false, 200, page, "text/html"}, false, false, 0, false},
	    {"a page though made", {true, false, 200, page, "text/html"}, false, false, 0, true},
	    {"half an answer", {true, false, 200, R"({"id":)"}, false, false, 0, false},
	    {"Ctrl-C", {}, true, true, 0, false},
	    {"Ctrl-C and lost after", {true, true}, true, false, 0, true},
	};
	return kinds;
}

bool IsWrite(const string &method, const string &path) {
	return method == "PUT" || method == "DELETE" ||
	       (method == "POST" && !StringUtil::EndsWith(path, "/bulkfetch") && !StringUtil::EndsWith(path, "/jql"));
}

//! One COMMIT of its own issues.
struct Case {
	const FaultKind *kind = nullptr; //!< none: how many requests there are
	int at = 0;                      //!< the request that fails, from 0
	string name;                     //!< in the summaries of its issues

	string text;                                     //!< what COMMIT said
	std::vector<std::vector<string>> log;            //!< of jira_last_commit()
	std::vector<std::pair<string, string>> requests; //!< method and path
	bool hit = false, on_write = false;
};

const std::vector<string> CHANGES = {"new",     "newer",   "edited", "moved", "deleted",
                                     "comment", "worklog", "link",   "upload"};

struct FaultDb : Db {
	FaultDb() {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		RegisterLastCommit(loader);
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		Secret("truth");
		Do("ATTACH '' AS jt (TYPE jira, SECRET truth, READ_ONLY false)");
		Do("SET GLOBAL jira_max_write_rows = 100000");
	}
	//! The issues that exist before: <case> edited, moved, deleted, talked, linked.
	void Prepare(const std::vector<Case> &cases) {
		string names;
		for (auto &one : cases) {
			names += (names.empty() ? "('" : ", ('") + one.name + "')";
		}
		Do("CREATE OR REPLACE TABLE mine AS SELECT n || w AS name FROM (VALUES " + names +
		   ") a(n), (VALUES (' edited'), (' moved'), (' deleted'), (' talked'), (' linked')) b(w)");
		Do("INSERT INTO jt.issues (project, issue_type, summary) SELECT {'key': 'DEV'}, {'name': 'Task'}, name FROM "
		   "mine");
		Do("CREATE OR REPLACE TABLE ids AS SELECT summary AS name, id, key FROM jt.issues WHERE summary IN (SELECT "
		   "name FROM mine)");
		REQUIRE(One("SELECT count(*) FROM ids") == std::to_string(cases.size() * 5));
	}
};

//! A connection of its own, and a way to Jira of its own: what one meets the others do not notice.
class Worker {
public:
	Worker(FaultDb &db, int number) : name("w" + std::to_string(number)), between(Env("JIRA_MOCK_URL")), con(db.db) {
		Run("CREATE SECRET " + name + " (TYPE jira, SITE '" + between.Url() +
		    "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		Run("ATTACH '' AS " + name + " (TYPE jira, SECRET " + name + ", READ_ONLY false, ALLOW_DELETE true)");
	}
	std::vector<string> mistakes;

	void Play(Case &one) {
		const auto id = [&](const string &which) {
			return "(SELECT id FROM ids WHERE name = '" + one.name + " " + which + "')";
		};
		const auto issues = name + ".issues";
		Run("SET jira_max_retries = " + std::to_string(one.kind ? one.kind->retries : 0));
		Run("BEGIN");
		// in another project than the thousand issues that Prepare made: a lost one is searched for among them
		Run("INSERT INTO " + issues + " (project, issue_type, summary) VALUES ({'key': 'SUP'}, {'name': 'Task'}, '" +
		    one.name + " new'), ({'key': 'SUP'}, {'name': 'Task'}, '" + one.name + " newer')");
		Run("UPDATE " + issues + " SET summary = '" + one.name + " is edited' WHERE id = " + id("edited"));
		Run("UPDATE " + issues + " SET status = {'name': 'Done'} WHERE id = " + id("moved"));
		Run("DELETE FROM " + issues + " WHERE id = " + id("deleted"));
		Run("INSERT INTO " + name + ".comments (issue_id, body) SELECT " + id("talked") + ", '" + one.name + "'");
		Run("INSERT INTO " + name + ".worklogs (issue_id, time_spent_seconds, comment) SELECT " + id("talked") +
		    ", 600, '" + one.name + "'");
		Run("INSERT INTO " + name + ".links (issue_id, relation, linked_issue_id) SELECT " + id("talked") +
		    ", 'blocks', " + id("linked"));
		Run("INSERT INTO " + name + ".uploads (issue_id, filename, content) SELECT " + id("talked") + ", '" + one.name +
		    " upload', '" + one.name + "'");
		between.Break([&](const string &method, const string &path, Fault &fault) {
			std::lock_guard<std::mutex> guard(lock);
			const auto number = static_cast<int>(one.requests.size());
			one.requests.emplace_back(method, path);
			if (!one.kind || number != one.at) {
				return false;
			}
			one.hit = true;
			one.on_write = IsWrite(method, path);
			if (one.kind->interrupts) {
				con.Interrupt();
			}
			fault = one.kind->fault;
			return !one.kind->passes;
		});
		const auto result = con.Query("COMMIT");
		between.Break(nullptr);
		one.text = result->HasError() ? result->GetErrorObject().RawMessage() : "";
		const auto log = con.Query(
		    "SELECT status, verification, may_have_mailed, error_message FROM jira_last_commit() ORDER BY seq");
		if (log->HasError()) {
			mistakes.push_back(one.name + ": " + log->GetError());
			return;
		}
		for (auto &row : *log) {
			one.log.emplace_back();
			for (idx_t i = 0; i < 4; i++) {
				const auto value = row.GetBaseValue(i);
				one.log.back().push_back(value.IsNull() ? "" : value.ToString());
			}
		}
	}

private:
	void Run(const string &sql) {
		const auto result = con.Query(sql);
		if (result->HasError()) {
			mistakes.push_back(sql + ": " + result->GetError());
		}
	}

	const string name;
	std::mutex lock; // each connection to the proxy has a thread
	Between between;
	Connection con;
};

void PlayAll(FaultDb &db, std::vector<Case> &cases, size_t at_a_time) {
	std::atomic<size_t> next {0};
	std::vector<unique_ptr<Worker>> workers;
	static int number = 0;
	for (size_t i = 0; i < MinValue(at_a_time, cases.size()); i++) {
		workers.push_back(make_uniq<Worker>(db, number++));
	}
	std::vector<std::thread> threads;
	for (auto &worker : workers) {
		threads.emplace_back([&cases, &next, &worker] {
			for (size_t i; (i = next++) < cases.size();) {
				worker->Play(cases[i]);
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	for (auto &worker : workers) {
		for (auto &mistake : worker->mistakes) {
			FAIL_CHECK(mistake);
		}
	}
}

string FirstOf(QueryResult &result) {
	if (result.HasError()) {
		return result.GetError();
	}
	for (auto &row : result) {
		return row.GetBaseValue(0).ToString();
	}
	return "no row";
}

//! How often each change of each case is there in Jira, as "<case> <change>".
std::map<string, int> Truth(FaultDb &db) {
	std::map<string, int> made;
	const auto add = [&](const string &sql) {
		const auto result = db.con.Query(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		for (auto &row : *result) {
			made[row.GetBaseValue(0).ToString()] += 1;
		}
	};
	db.Do("CREATE OR REPLACE TABLE now AS SELECT id, summary, status.name AS status FROM jt.issues");
	add("SELECT summary FROM now WHERE summary LIKE '% new' OR summary LIKE '% newer'");
	add("SELECT replace(summary, ' is', '') FROM now WHERE summary LIKE '% is edited'");
	add("SELECT name FROM ids JOIN now USING (id) WHERE name LIKE '% moved' AND status = 'Done'");
	add("SELECT name FROM ids WHERE name LIKE '% deleted' AND id NOT IN (SELECT id FROM now)");
	add("SELECT replace(i.name, 'talked', 'comment') FROM ids i JOIN jt.comments c ON c.issue_id = i.id WHERE i.name "
	    "LIKE '% talked'");
	add("SELECT replace(i.name, 'talked', 'worklog') FROM ids i JOIN jt.worklogs w ON w.issue_id = i.id WHERE i.name "
	    "LIKE '% talked'");
	add("SELECT replace(i.name, 'talked', 'link') FROM ids i JOIN jt.links l ON l.issue_id = i.id WHERE i.name LIKE '% "
	    "talked' AND l.relation = 'blocks'");
	add("SELECT unnest(regexp_extract_all(jira_mock('GET', '/__mock/attachments'), '\"filename\": *\"([^\"]*)\"', 1))");
	return made;
}

} // namespace

TEST_CASE("a fault at each request of a COMMIT with every kind of change", "[commit][commit_faults]") {
	FaultDb db;
	std::vector<Case> dry(1);
	dry[0].name = "dry";
	db.Prepare(dry);
	PlayAll(db, dry, 1);
	REQUIRE(dry[0].text.empty());
	const auto requests = dry[0].requests;
	CHECK(std::count_if(requests.begin(), requests.end(),
	                    [](const std::pair<string, string> &r) { return IsWrite(r.first, r.second); }) == 8);
	REQUIRE(dry[0].log.size() == CHANGES.size());
	for (auto &row : dry[0].log) {
		CHECK(row[0] == "applied");
	}

	std::vector<Case> cases;
	for (auto &kind : Kinds()) {
		for (size_t at = 0; at < requests.size(); at++) {
			if (kind.only_writes && !IsWrite(requests[at].first, requests[at].second)) {
				continue;
			}
			Case one;
			one.kind = &kind;
			one.at = static_cast<int>(at);
			one.name = "f" + std::to_string(cases.size());
			cases.push_back(one);
		}
	}
	db.Prepare(cases);
	// more at a time, and the mock needs so long for each search that the 30 s for a lost change are over before the
	// first
	PlayAll(db, cases, 6);
	const auto made = Truth(db);

	for (auto &one : cases) {
		auto &request = requests[one.at];
		string log;
		for (auto &row : one.log) {
			log += "\n ";
			for (auto &value : row) {
				log += " | " + value;
			}
		}
		INFO(one.kind->name << " at request " << one.at << ", " << request.first << " " << request.second << "\n"
		                    << one.text << log);
		CHECK(one.hit);
		REQUIRE(one.log.size() == CHANGES.size());
		// no change goes out twice, but one that Jira put off
		std::map<string, int> sent;
		for (auto &r : one.requests) {
			if (IsWrite(r.first, r.second)) {
				sent[r.first + " " + r.second]++;
			}
		}
		const bool again = string(one.kind->name) == "429 and again" && one.on_write;
		int repeated = 0;
		for (auto &entry : sent) {
			repeated += entry.second - 1;
		}
		CHECK(repeated == (again ? 1 : 0));

		std::map<string, int> count;
		for (size_t i = 0; i < CHANGES.size(); i++) {
			const auto found = made.find(one.name + " " + CHANGES[i]);
			const int times = found == made.end() ? 0 : found->second;
			auto &row = one.log[i];
			INFO(CHANGES[i] << ": " << times << " times in Jira");
			count[row[0]]++;
			CHECK(times <= 1);
			if (row[0] == "applied") {
				CHECK(times == 1);
				CHECK((row[1] == "matched" || row[1] == (CHANGES[i] == "deleted" ? "" : "unverifiable")));
				CHECK((row[1] != "unverifiable" || !row[3].empty()));
			} else {
				CHECK((row[0] == "rejected" || row[0] == "skipped" || row[0] == "unknown"));
				CHECK(times == 0); // what was made is found, also if its answer was lost
				CHECK_FALSE(row[3].empty());
				CHECK(row[1].empty());
			}
			CHECK(row[2].empty() == (row[0] == "unknown"));
			CHECK((row[2] != "true" || row[0] == "applied"));
		}
		const bool open = one.on_write && !one.kind->passes && !one.kind->fault.carried_out &&
		                  (one.kind->fault.drop || one.kind->fault.status == 200 || one.kind->fault.status == 500);
		CHECK((count["unknown"] > 0) == open);
		CHECK(count["rejected"] ==
		      (one.on_write && string(one.kind->name) == "403" ? (one.log[0][0] == "rejected") + 1 : 0));
		if (one.kind->interrupts && one.text == "Interrupted!") {
			continue; // DuckDB's own word; the log is right all the same
		}
		CHECK(one.text.empty() == (count["applied"] == static_cast<int>(CHANGES.size())));
		CHECK((one.text.find("The outcome of ") != string::npos) == open);
	}
}

TEST_CASE("Ctrl-C while a statement reads what it needs", "[commit][commit_faults][cancel]") {
	FaultDb db;
	Between between(Env("JIRA_MOCK_URL"));
	Connection con(db.db);
	const auto run = [&](const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetErrorObject().RawMessage() : string();
	};
	REQUIRE(run("CREATE SECRET j (TYPE jira, SITE '" + between.Url() +
	            "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')") == "");
	REQUIRE(run("ATTACH '' AS jw (TYPE jira, SECRET j, READ_ONLY false, ALLOW_DELETE true)") == "");
	REQUIRE(run("INSERT INTO jw.worklogs (issue_key, time_spent_seconds) VALUES ('DEV-1', 60)") == "");
	const string log = "SELECT count(*) FROM jira_last_commit() WHERE table_name = 'worklogs' AND status = 'applied'";
	const auto logged = [&] {
		return FirstOf(*con.Query(log));
	};
	std::mutex lock;
	std::atomic<int> asked {0}, stop_at {-1}, writes {0}; // set here, read by the threads of the proxy
	std::atomic<bool> hit {false};
	between.Break([&](const string &method, const string &path, Fault &) {
		bool now;
		{
			std::lock_guard<std::mutex> guard(lock);
			now = asked++ == stop_at;
			hit = hit || now;
			writes += IsWrite(method, path);
			if (now) {
				con.Interrupt();
			}
		}
		if (now) {
			std::this_thread::sleep_for(std::chrono::milliseconds(400)); // so that nobody has the answer before
		}
		return false;
	});
	const std::vector<string> statements = {
	    "INSERT INTO jw.issues (project, issue_type, summary, assignee) VALUES ({'key': 'DEV'}, {'name': 'Task'}, 'x', "
	    "{'name': 'Priya Raman'})",
	    "UPDATE jw.issues SET summary = 'x', description = 'y', assignee = {'name': 'Priya Raman'} WHERE key = 'DEV-4'",
	    "UPDATE jw.issues SET status = {'name': 'Done'} WHERE key = 'DEV-4'",
	    "DELETE FROM jw.issues WHERE key = 'DEV-4'",
	    "INSERT INTO jw.comments (issue_key, body) VALUES ('DEV-4', 'x')",
	    "INSERT INTO jw.worklogs (issue_key, time_spent_seconds) VALUES ('DEV-4', 60)",
	    "INSERT INTO jw.links (issue_key, relation, linked_issue_key) VALUES ('DEV-4', 'blocks', 'DEV-6')",
	    "INSERT INTO jw.uploads (issue_key, filename, content) VALUES ('DEV-4', 'x.txt', 'x')"};
	for (auto &statement : statements) {
		INFO(statement);
		for (int i = 0;; i++) {
			INFO("request " << i);
			REQUIRE(run("BEGIN") == "");
			asked = 0;
			hit = false;
			stop_at = i;
			const auto said = run(statement);
			stop_at = -1;
			if (!hit) { // it needs no more requests than that; some are asked only once in a session
				CHECK(i > 0);
				CHECK(said == "");
				REQUIRE(run("ROLLBACK") == "");
				break;
			}
			CHECK(said == "Interrupted!");
			run("COMMIT"); // 2.0 calls it a success, and takes it for a ROLLBACK
			CHECK(writes == 0);
			CHECK(logged() == "1"); // still that of the COMMIT before
		}
	}
	between.Break(nullptr);
	// after the last Interrupt(), which ThreadSanitizer cannot know, as DuckDB's flag orders nothing
	std::lock_guard<std::mutex> guard(lock);
}

TEST_CASE("two connections change the same issue at the same moment", "[commit][commit_faults][threads]") {
	FaultDb db;
	const int rounds = 8;
	std::vector<string> mistakes[2];
	std::vector<std::thread> threads;
	for (int who = 0; who < 2; who++) {
		db.Do("ATTACH '' AS c" + std::to_string(who) + " (TYPE jira, SECRET truth, READ_ONLY false)");
	}
	for (int who = 0; who < 2; who++) {
		threads.emplace_back([&, who] {
			Connection con(db.db);
			const auto c = "c" + std::to_string(who), me = std::to_string(who);
			for (int round = 0; round < rounds; round++) {
				const auto text = me + "/" + std::to_string(round);
				for (auto &sql : std::vector<string> {
				         "BEGIN",
				         "UPDATE " + c + ".issues SET " +
				             (who ? "due_date = DATE '2027-01-01' + " + std::to_string(round)
							      : "summary = '" + text + "'") +
				             " WHERE key = 'DEV-4'",
				         "INSERT INTO " + c + ".comments (issue_key, body) VALUES ('DEV-4', '" + text + "')",
				         "INSERT INTO " + c +
				             ".issues (project, issue_type, summary) VALUES ({'key': 'DEV'}, {'name': 'Task'}, 'by " +
				             text + "')",
				         "COMMIT"}) {
					const auto result = con.Query(sql);
					if (result->HasError()) {
						mistakes[who].push_back(sql + ": " + result->GetError());
					}
				}
				const auto log = con.Query("SELECT count(*) || ' ' || count(*) FILTER (status = 'applied' AND "
				                           "verification = 'matched') || ' ' || count(*) FILTER (summary = 'by " +
				                           text + "') FROM jira_last_commit()");
				const auto got = FirstOf(*log);
				if (got != "3 3 1") {
					mistakes[who].push_back(text + ": " + got);
				}
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	for (auto &list : mistakes) {
		for (auto &mistake : list) {
			FAIL_CHECK(mistake);
		}
	}
	CHECK(db.One("SELECT summary || ' ' || due_date FROM jt.issues WHERE key = 'DEV-4'") == "0/7 2027-01-08");
	CHECK(db.One("SELECT count(DISTINCT body) || ' ' || count(*) FROM jt.comments WHERE issue_key = 'DEV-4' AND body "
	             "SIMILAR TO '[01]/[0-7]'") == "16 16");
	CHECK(db.One("SELECT count(DISTINCT summary) || ' ' || count(*) FROM jt.issues WHERE summary LIKE 'by %'") ==
	      "16 16");
}
