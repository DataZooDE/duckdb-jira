// The issues that a scan asked for and did not get (jira_unread.hpp), against the mock: test/duckdb/run.sh. `own` is a
// connection that listens, as the internal one of jira_sync does; `user` is anybody's.
#include "jira_json.hpp"
#include "jira_register.hpp"
#include "jira_unread.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <set>
#include <thread>

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;

namespace {

using Ids = std::set<string>;

constexpr const char *FETCH = "/rest/api/3/issue/bulkfetch";
constexpr const char *CHANGES = "/rest/api/3/changelog/bulkfetch";

struct Table {
	string name, issue_id, value; //!< value: a column whose blocks are small
};
const std::vector<Table> TABLES {{"issues", "id", "description"},
                                 {"comments", "issue_id", "body"},
                                 {"worklogs", "issue_id", "comment"},
                                 {"links", "issue_id", "relation"},
                                 {"changelog", "issue_id", "to_text"}};

struct Db {
	DuckDB db;
	Connection user, own;
	shared_ptr<UnreadIssues> heard;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	Db() : db(nullptr, Config()), user(db), own(db) {
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterCatalog(loader);
		RegisterPing(loader);
		RegisterConversionFailures(loader);
		RegisterOptimizer(loader); // LIMIT and count(*) reach the scan
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SET GLOBAL threads = 4");
		Control("reset", "{}");
		const auto url = std::getenv("JIRA_MOCK_URL");
		Do("CREATE SECRET j (TYPE jira, SITE '" + string(url ? url : "") +
		   "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		Do("ATTACH '' AS j (TYPE jira, SECRET j)");
		heard = UnreadIssues::Listen(*own.context);
	}
	void Do(const string &sql) {
		Rows(user, sql);
	}
	//! The first column, sorted.
	std::multiset<string> Rows(Connection &con, const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		std::multiset<string> out;
		for (auto &row : *result) {
			out.insert(row.IsNull(0) ? "NULL" : row.template GetValue<string>(0));
		}
		return out;
	}
	string One(const string &sql) {
		const auto rows = Rows(user, sql);
		return rows.empty() ? "" : *rows.begin();
	}
	string Id(const string &key) {
		return One("SELECT id FROM j.issues WHERE key = '" + key + "'");
	}
	//! What a query on the connection that listens did not get.
	UnreadReport Report(const string &sql) {
		Rows(own, sql);
		return heard->Take();
	}
	//! The same if it fails.
	UnreadReport Failed(const string &sql, const string &error) {
		{
			const auto result = own.Query(sql);
			INFO(sql);
			REQUIRE(result->HasError());
			CHECK_THAT(result->GetError(), ContainsSubstring(error));
		}
		return heard->Take();
	}
	void Control(const string &what, const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/" + what + "', '" + StringUtil::Replace(json, "'", "''") + "')");
	}
	void Forget() {
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
	//! Path and body of each request.
	std::multiset<string> Requests() {
		const auto log = One("SELECT jira_mock('GET', '/__mock/requests')");
		std::multiset<string> out;
		const auto doc = ReadJson(log);
		size_t i, n;
		duckdb_yyjson::yyjson_val *entry;
		yyjson_arr_foreach(JsonRoot(doc), i, n, entry) {
			const std::unique_ptr<char, void (*)(void *)> body(
			    yyjson_val_write(JsonMember(entry, "body"), duckdb_yyjson::YYJSON_WRITE_NOFLAG, nullptr), std::free);
			auto text = JsonText(entry, "path") + " " + (body ? body.get() : "");
			const string token = "\"nextPageToken\":\""; // another one each time
			const auto at = text.find(token);
			if (at != string::npos) {
				text.erase(at + token.size(), text.find('"', at + token.size()) - at - token.size());
			}
			out.insert(text);
		}
		return out;
	}
};

string List(const Ids &ids) {
	string out;
	for (auto &id : ids) {
		out += (out.empty() ? "'" : ", '") + id + "'";
	}
	return out;
}
//! As a member of a fault.
string Json(const Ids &ids) {
	return "[" + StringUtil::Replace(List(ids), "'", "\"") + "]";
}
string Fault(const string &path, const string &rest) {
	return "{\"path\": \"" + path + "\", " + rest + "}";
}
string ById(const Table &table, const Ids &ids, const string &catalog = "j") {
	return "SELECT " + table.issue_id + ", " + table.value + " FROM " + catalog + "." + table.name + " WHERE " +
	       table.issue_id + " IN (" + List(ids) + ")";
}
Ids Distinct(const std::multiset<string> &rows) {
	return Ids(rows.begin(), rows.end());
}

} // namespace

TEST_CASE("the ids that did not come are named, for every table that is read by id", "[unread]") {
	Db db;
	db.Control("change", R"({"add_issues": 150, "project": "DEV"})");
	const auto all = Distinct(db.Rows(db.user, "SELECT id FROM j.issues"));
	REQUIRE(all.size() == 231); // three blocks of comments, worklogs and links
	std::vector<string> each(all.begin(), all.end());
	const Ids left_out {each[0], each[99], each[150], each[230]};
	auto asked = all;
	asked.insert("999999999"); // no such issue
	auto unread = left_out;
	unread.insert("999999999");
	for (auto streams : {"1", "4", "16"}) {
		db.Do("SET GLOBAL jira_max_streams = " + string(streams));
		for (auto &table : TABLES) {
			INFO(table.name << ", " << streams << " streams");
			db.Control("faults", "[" + Fault(FETCH, "\"times\": 100, \"omit\": " + Json(left_out)) + "]");
			Ids came;
			for (auto &id : db.Rows(db.own, ById(table, asked))) {
				came.insert(id);
			}
			const auto report = db.heard->Take();
			CHECK(report.complete);
			CHECK(report.asked == 232);
			CHECK(report.ids == unread);
			for (auto &id : unread) {
				CHECK(came.count(id) == 0);
			}

			db.Control("faults", "[]");
			const auto next = db.Report(ById(table, all));
			CHECK(next.complete);
			CHECK(next.asked == 231);
			CHECK(next.ids.empty());
		}
	}
}

TEST_CASE("the way jira_sync reads: into a temporary table, by a variable", "[unread]") {
	Db db;
	const auto sup2 = db.Id("SUP-2");
	db.Control("faults", "[" + Fault(FETCH, R"("omit": ["SUP-2"])") + "]");
	db.Rows(db.own, "SET VARIABLE wanted = ['" + sup2 + "', '" + db.Id("SUP-3") + "']");
	const auto report = db.Report("CREATE TEMP TABLE read_rows AS SELECT id, issue_id FROM j.comments WHERE issue_id IN "
	                              "getvariable('wanted')");
	CHECK(report.complete);
	CHECK(report.asked == 2);
	CHECK(report.ids == Ids {sup2});
}

TEST_CASE("listed issues that did not come are named, with every number of streams", "[unread]") {
	Db db;
	db.Control("config", R"({"max_id_page": 30})"); // 81 issues: three pages of ids and three blocks
	const Ids left_out {db.Id("DEV-1"), db.Id("SUP-2"), db.Id("HR-1")};
	for (auto streams : {"1", "4", "16"}) {
		db.Do("SET GLOBAL jira_max_streams = " + string(streams));
		for (auto &table : TABLES) {
			INFO(table.name << ", " << streams << " streams");
			db.Control("faults", "[" + Fault(FETCH, "\"times\": 100, \"omit\": " + Json(left_out)) + "]");
			const auto report = db.Report("SELECT " + table.issue_id + ", " + table.value + " FROM j." + table.name);
			CHECK(report.asked == 81);
			if (table.name == "changelog") { // only changelog/bulkfetch was asked, which names nothing
				CHECK_FALSE(report.complete);
				continue;
			}
			CHECK(report.complete);
			CHECK(report.ids == left_out);
		}
	}
}

TEST_CASE("an issue in issueErrors is not one that is missing", "[unread]") {
	Db db;
	const auto sup2 = db.Id("SUP-2");
	const auto &table = TABLES[GENERATE(0, 1, 2, 3, 4)];
	INFO(table.name);
	const auto sql = ById(table, {sup2, db.Id("SUP-3")});
	const string late = R"("issue_errors": ["SUP-2"], "message": "Try again.")";
	// it comes when it is asked for again
	db.Control("faults", "[" + Fault(FETCH, late) + "]");
	auto report = db.Report(sql);
	CHECK((report.complete && report.asked == 2 && report.ids.empty()));
	// then it is missing without a word
	db.Control("faults", "[" + Fault(FETCH, late) + ", " + Fault(FETCH, R"("omit": ["SUP-2"])") + "]");
	report = db.Report(sql);
	CHECK((report.complete && report.asked == 2));
	CHECK(report.ids == Ids {sup2});
	// Jira cannot deliver it at all: an error, and nobody says that it is missing
	db.Control("faults", "[" + Fault(FETCH, late + ", \"times\": 1000") + "]");
	report = db.Failed(sql, "Jira could not deliver issue " + sup2 + ", although asked several times: Try again.");
	CHECK_FALSE(report.complete);
	CHECK(report.ids.empty());
}

TEST_CASE("an issue that moves out of PROJECTS, or goes while its comments are read", "[unread]") {
	Db db;
	db.Do("ATTACH '' AS sup (TYPE jira, SECRET j, PROJECTS ['SUP'])");
	const auto sup2 = db.Id("SUP-2");
	const Ids both {sup2, db.Id("SUP-3")};
	const auto prepare = [&](const string &path, const string &what) {
		db.Control("reset", "{}");
		db.Control("change", R"([{"add_comment": "SUP-2", "count": 30}, {"add_worklog": "SUP-2", "count": 30},
		                         {"edit": "SUP-2", "fields": {"summary": "x"}}])");
		db.Control("faults", "[" + Fault(path, "\"do\": " + what) + "]");
	};
	const string moves = R"({"move": "SUP-2", "to": "HR"})", goes = R"({"delete": "SUP-2"})";
	struct Case {
		int table;
		string path;
	};
	const std::vector<Case> cases {{0, FETCH},
	                               {1, FETCH},
	                               {2, FETCH},
	                               {3, FETCH},
	                               {4, FETCH},
	                               {1, "/rest/api/3/issue/SUP-2/comment"},
	                               {2, "/rest/api/3/issue/SUP-2/worklog"},
	                               {4, CHANGES}};
	for (auto &c : cases) {
		auto &table = TABLES[c.table];
		INFO(table.name << " " << c.path);
		prepare(c.path, moves);
		auto report = db.Report(ById(table, both, "sup"));
		CHECK((report.complete && report.asked == 2));
		CHECK(report.ids == Ids {sup2});
		if (c.path == CHANGES) {
			continue; // without PROJECTS nobody looks at the issues again
		}
		prepare(c.path, goes);
		report = db.Report(ById(table, both));
		CHECK((report.complete && report.asked == 2));
		CHECK(report.ids == Ids {sup2});
	}
}

TEST_CASE("a changelog that lacks an issue looks like one without changes", "[unread]") {
	Db db;
	db.Control("change", R"({"edit": "DEV-2", "fields": {"summary": "x"}})");
	const auto dev2 = db.Id("DEV-2");
	const auto sql = ById(TABLES[4], {dev2, db.Id("DEV-3")});
	CHECK(db.Rows(db.own, sql).count(dev2) > 0);
	db.heard->Take();
	db.Control("faults", "[" + Fault(CHANGES, "\"omit\": [\"" + dev2 + "\"]") + "]");
	CHECK(db.Rows(db.own, sql).count(dev2) == 0);
	const auto report = db.heard->Take();
	CHECK((report.complete && report.asked == 2 && report.ids.empty())); // about issue/bulkfetch alone
}

TEST_CASE("a scan that did not run to its end does not look as if nothing were missing", "[unread]") {
	Db db;
	db.Control("change", R"({"add_issues": 150, "project": "DEV"})");
	const auto all = Distinct(db.Rows(db.user, "SELECT id FROM j.issues"));
	db.Do("SET GLOBAL jira_max_streams = 2");
	const auto &table = TABLES[GENERATE(0, 1, 2, 3)];
	INFO(table.name);
	const auto by_id = ById(table, all);
	const auto listed = "SELECT " + table.issue_id + ", " + table.value + " FROM j." + table.name;

	// DuckDB 1.5 can gather the few rows of a filter until the scan ends: then everything was asked for after all
	const Ids last {*all.rbegin()};
	db.Control("faults", "[" + Fault(FETCH, "\"times\": 100, \"omit\": " + Json(last)) + "]");
	const auto limited = db.Report(by_id + " LIMIT 1");
	CHECK((!limited.complete || limited.ids == last));
	if (table.name == "issues" || DATAZOO_HTTP_DUCKDB_2) {
		CHECK_FALSE(limited.complete);
	}
	db.Control("faults", "[]");
	CHECK_FALSE(db.Report(listed + " LIMIT 1").complete);
	CHECK(db.Report(by_id + " LIMIT 100000").complete); // it needed all of them
	CHECK(db.Report(listed + " LIMIT 100000").complete);

	db.Control("faults", "[" + Fault(FETCH, R"("skip": 1, "status": 500)") + "]");
	CHECK_FALSE(db.Failed(by_id, "Jira 500 on POST").complete);
	db.Control("faults", "[" + Fault(FETCH, R"("skip": 1, "status": 500)") + "]");
	CHECK_FALSE(db.Failed(listed, "Jira 500 on POST").complete);
	db.Control("faults", "[" + Fault("/rest/api/3/search/jql", R"("status": 500)") + "]");
	CHECK_FALSE(db.Failed(listed, "Jira 500 on POST").complete);

	db.Control("faults", "[" + Fault(FETCH, R"("skip": 1, "delay_ms": 5000, "times": 100)") + "]");
	std::thread interrupt([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(700));
		db.own.Interrupt();
	});
	const auto report = db.Failed(by_id, "Interrupt");
	interrupt.join();
	CHECK_FALSE(report.complete);
	db.Control("faults", "[]");

	// the scan came to its end, the query did not
	CHECK_FALSE(db.Failed("SELECT CASE WHEN count(*) >= 0 THEN error('too late') END FROM (" + by_id + ")", "too late")
	                .complete);
	CHECK(db.Report(by_id).complete);
}

TEST_CASE("a scan that does not ask by id says so", "[unread]") {
	Db db;
	const auto id = db.Id("SUP-2");
	const auto complete = [&](const string &sql) { return db.Report(sql).complete; };
	CHECK_FALSE(complete("SELECT count(*) FROM j.issues"));
	CHECK_FALSE(complete("SELECT id, summary FROM j.issues LIMIT 100"));
	CHECK_FALSE(complete("SELECT id FROM j.issues WHERE key IN ('SUP-2', 'NOSUCH-1')")); // OLD-1 can bring NEW-7
	CHECK_FALSE(complete("SELECT id FROM j.comments WHERE issue_key = 'SUP-2'"));
	CHECK_FALSE(complete("SELECT 1"));
	// two scans: both have to be complete, and both are in the report
	const auto one = ById(TABLES[0], {id, "999999991"}), other = ById(TABLES[1], {id, "999999992"});
	const auto both = db.Report("SELECT count(*) FROM (" + one + ") a, (" + other + ") b");
	CHECK(both.complete);
	CHECK(both.asked == 4);
	CHECK(both.ids == Ids {"999999991", "999999992"});
	CHECK_FALSE(complete("SELECT (SELECT count(*) FROM j.issues) + (SELECT count(id) FROM (" + one + "))"));
	// what is no id is not asked for: jira_sync compares the numbers
	CHECK(db.Report(ById(TABLES[0], {id, "x"})).asked == 1);
}

TEST_CASE("a report belongs to one query of one connection", "[unread]") {
	Db db;
	const auto id = db.Id("SUP-2");
	const auto missing = [&](const string &no_such) { return ById(TABLES[1], {id, no_such}); };
	const auto empty = [](const UnreadReport &report) {
		return !report.complete && report.asked == 0 && report.ids.empty();
	};
	CHECK(empty(db.heard->Take()));
	CHECK(db.Report(missing("999999991")).ids == Ids {"999999991"});
	CHECK(empty(db.heard->Take())); // once
	CHECK(db.Report(missing("999999992")).ids == Ids {"999999992"});
	// not of an earlier query of the same connection
	db.Rows(db.own, missing("999999993"));
	CHECK(empty(db.Report("SELECT 1")));
	db.Rows(db.own, missing("999999993"));
	CHECK(db.Report(ById(TABLES[0], {id})).ids.empty());
	// nor of a user's, who has none
	db.Rows(db.user, missing("999999994"));
	CHECK(empty(db.heard->Take()));
	CHECK_FALSE(UnreadIssues::Begin(*db.user.context));

	std::vector<std::thread> threads;
	std::atomic<int> wrong {0};
	for (int t = 0; t < 6; t++) {
		threads.emplace_back([&, t] {
			Connection con(db.db);
			const bool listens = t % 3 != 0;
			const auto heard = listens ? UnreadIssues::Listen(*con.context) : nullptr;
			for (int i = 0; i < 10; i++) {
				const auto no_such = std::to_string(900000000 + t * 100 + i);
				wrong += con.Query(missing(no_such))->HasError();
				if (listens) {
					const auto report = heard->Take();
					wrong += !(report.complete && report.asked == 2 && report.ids == Ids {no_such});
				}
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(wrong == 0);
}

TEST_CASE("listening changes neither the rows nor the requests", "[unread]") {
	Db db;
	db.Control("config", R"({"max_id_page": 30})");
	db.Do("ATTACH '' AS sup (TYPE jira, SECRET j, PROJECTS ['SUP'])");
	db.Do("SET GLOBAL jira_max_streams = 1");
	std::vector<string> queries {"SELECT id, summary FROM j.issues LIMIT 5", "SELECT count(*) FROM j.issues",
	                             "SELECT id FROM j.issues WHERE key IN ('SUP-2', 'NOSUCH-1')"};
	for (auto &table : TABLES) {
		const auto columns = table.issue_id + " || coalesce(' ' || " + table.value + ", '')";
		for (auto catalog : {"j.", "sup."}) {
			queries.push_back("SELECT " + columns + " FROM " + catalog + table.name);
			queries.push_back(queries.back() + " WHERE " + table.issue_id + " IN ('" + db.Id("SUP-2") + "', '" +
			                  db.Id("DEV-1") + "', '999999999')");
		}
	}
	for (auto &sql : queries) {
		INFO(sql);
		db.Rows(db.user, sql); // from now on names and login are known
		db.Forget();
		const auto rows = db.Rows(db.user, sql);
		const auto requests = db.Requests();
		db.Forget();
		CHECK(db.Rows(db.own, sql) == rows);
		CHECK(db.Requests() == requests);
		CHECK_FALSE(requests.empty());
	}
}
