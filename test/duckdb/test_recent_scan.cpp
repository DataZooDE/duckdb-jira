// Own writes are seen at once (package 6 of docs/design/writes.md): issues that the login changed lately are read
// although Jira's search does not show them as they are yet. Against the mock: test/duckdb/run.sh.
#include "jira_catalog.hpp"
#include "jira_json.hpp"
#include "jira_recent.hpp"
#include "jira_register.hpp"
#include "jira_unread.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstdlib>
#include <set>

using namespace duckdb;
using namespace duckdb::jira;

namespace {

using Rows = std::multiset<string>;
using Ids = std::vector<string>;

constexpr const char *SEARCH = "/rest/api/3/search/jql";
constexpr const char *FETCH = "/rest/api/3/issue/bulkfetch";
constexpr const char *CHANGES = "/rest/api/3/changelog/bulkfetch";

//! Each table with one text per row, which no two rows share and which shows a change.
struct Table {
	string name, row, issue_id;
};
const std::vector<Table> TABLES {{"issues", "concat_ws(' ', id, key, summary, labels::VARCHAR)", "id"},
                                 {"comments", "concat_ws(' ', issue_id, issue_key, id)", "issue_id"},
                                 {"worklogs", "concat_ws(' ', issue_id, issue_key, id)", "issue_id"},
                                 {"links", "concat_ws(' ', issue_id, issue_key, id, direction)", "issue_id"},
                                 {"changelog", "concat_ws(' ', issue_id, issue_key, id, field, to_text)", "issue_id"}};

string Select(const Table &table, const string &catalog) {
	return "SELECT " + table.row + " FROM " + catalog + "." + table.name;
}

struct Db {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	//! `reset`: false for a second instance beside the first, which remembers nothing.
	explicit Db(bool reset = true) : db(nullptr, Config()), con(db) {
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterCatalog(loader);
		RegisterPing(loader);
		RegisterQuery(loader);
		RegisterConversionFailures(loader);
		RegisterOptimizer(loader);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SET GLOBAL threads = 4");
		if (reset) {
			Control("reset", "{}");
		}
		const auto url = std::getenv("JIRA_MOCK_URL");
		Do("CREATE SECRET j (TYPE jira, SITE '" + string(url ? url : "") +
		   "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		Do("ATTACH '' AS j (TYPE jira, SECRET j)");
		Do("ATTACH '' AS two (TYPE jira, SECRET j, PROJECTS ['SUP', 'DEV'])");
	}
	void Do(const string &sql) {
		Of(sql);
	}
	//! The first column, sorted.
	Rows Of(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		Rows out;
		for (auto &row : *result) {
			out.insert(row.IsNull(0) ? "NULL" : row.template GetValue<string>(0));
		}
		return out;
	}
	string One(const string &sql) {
		const auto rows = Of(sql);
		return rows.empty() ? "no row" : *rows.begin();
	}
	string Id(const string &key) {
		return One("SELECT id FROM j.issues WHERE key = '" + key + "'");
	}
	void Control(const string &what, const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/" + what + "', '" + StringUtil::Replace(json, "'", "''") + "')");
	}
	void Change(const string &json) {
		Control("change", json);
	}
	//! The search takes nothing in from now on.
	void Freeze() {
		Change(R"({"freeze_index": true})");
	}
	void Thaw() {
		Change(R"({"thaw_index": true})");
	}
	//! The key that the next new issue of a project gets; call it before the search is held back.
	string NextKey(const string &project, int more = 0) {
		const auto last =
		    One("SELECT max(split_part(key, '-', 2)::INTEGER) FROM j.issues WHERE key LIKE '" + project + "-%'");
		return project + "-" + std::to_string(std::stoi(last) + 1 + more);
	}
	//! What a COMMIT of this login will do.
	void Remember(const Ids &ids, std::chrono::seconds ago = std::chrono::seconds(0)) {
		con.context->RunFunctionInTransaction([&] {
			AttachedAs(*con.context, "j").site->Recent().Remember(ids, std::chrono::steady_clock::now() - ago);
		});
	}
	void Forget() {
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
	//! Path and body of each request, without page tokens, which are new each time.
	Rows Requests() {
		const auto log = One("SELECT jira_mock('GET', '/__mock/requests')");
		Rows out;
		const auto doc = ReadJson(log);
		size_t i, n;
		duckdb_yyjson::yyjson_val *entry;
		yyjson_arr_foreach(JsonRoot(doc), i, n, entry) {
			const std::unique_ptr<char, void (*)(void *)> body(
			    yyjson_val_write(JsonMember(entry, "body"), duckdb_yyjson::YYJSON_WRITE_NOFLAG, nullptr), std::free);
			auto text = JsonText(entry, "path") + " " + (body ? body.get() : "");
			const string token = "\"nextPageToken\":\"";
			const auto at = text.find(token);
			if (at != string::npos) {
				text.erase(at + token.size(), text.find('"', at + token.size()) - at - token.size());
			}
			out.insert(text);
		}
		return out;
	}
};

//! Those requests of `all` to this path.
std::vector<string> To(const Rows &all, const string &path) {
	std::vector<string> out;
	for (auto &request : all) {
		if (StringUtil::StartsWith(request, path + " ")) {
			out.push_back(request);
		}
	}
	return out;
}

//! What anybody reads once the search has taken everything in.
Rows Fresh(const string &sql) {
	Db other(false);
	return other.Of(sql);
}

} // namespace

TEST_CASE("remembered issues are read although the search lags, in all five tables", "[recent]") {
	Db db;
	const auto streams = GENERATE("1", "4");
	db.Do("SET GLOBAL jira_max_streams = " + string(streams));
	const auto key = db.NextKey("DEV");
	const auto sup2 = db.Id("SUP-2"), sup3 = db.Id("SUP-3"), sup4 = db.Id("SUP-4"), hr1 = db.Id("HR-1");
	db.Change(R"({"edit": "SUP-3", "fields": {"summary": "will be deleted"}})");
	db.Control("config", R"({"max_id_page": 30})"); // several pages of ids
	db.Freeze();
	db.Change(R"([{"add_issues": 1, "project": "DEV"}])");
	db.Change(StringUtil::Format(R"([{"add_comment": "%s"}, {"add_worklog": "%s"},
	    {"add_link": "%s", "to": "DEV-2", "type": "Blocks"}, {"edit": "%s", "fields": {"summary": "new"}},
	    {"edit": "SUP-2", "fields": {"summary": "changed"}}, {"delete": "SUP-3"}, {"move": "SUP-4", "to": "HR"},
	    {"edit": "HR-1", "fields": {"summary": "private"}}])",
	                             key, key, key, key));
	const auto added = db.Id(key);
	std::vector<Rows> stale;
	for (auto &table : TABLES) {
		stale.push_back(db.Of(Select(table, "j")));
		stale.push_back(db.Of(Select(table, "two")));
	}
	db.Remember({added, sup2, sup3, sup4, hr1});
	std::vector<Rows> got;
	for (auto &table : TABLES) {
		got.push_back(db.Of(Select(table, "j")));
		got.push_back(db.Of(Select(table, "two")));
	}
	db.Thaw();
	size_t at = 0;
	for (auto &table : TABLES) {
		for (auto &catalog : {"j", "two"}) {
			INFO(table.name << " of " << catalog << ", " << streams << " streams");
			const auto want = Fresh(Select(table, catalog));
			CHECK(got[at] == want); // none missing, none twice, none that is gone or outside of PROJECTS
			if (table.name != "issues") {
				CHECK(stale[at] != want); // the search does lag
			}
			at++;
		}
	}
	CHECK(got[0] != stale[0]);
}

TEST_CASE("changelog/bulkfetch is not asked for a remembered issue that is gone", "[recent]") {
	Db db;
	const auto sup3 = db.Id("SUP-3");
	db.Freeze();
	db.Change(R"({"delete": "SUP-3"})");
	db.Remember({sup3});
	db.Forget();
	db.Of(Select(TABLES[4], "j"));
	const auto requests = db.Requests();
	REQUIRE_FALSE(To(requests, CHANGES).empty());
	for (auto &request : To(requests, CHANGES)) {
		CHECK(request.find(sup3) == string::npos);
	}
}

TEST_CASE("count(*) and LIMIT are right at once after a change", "[recent]") {
	Db db;
	const auto key = db.NextKey("DEV");
	const auto sup3 = db.Id("SUP-3");
	db.Do("PREPARE counted AS SELECT count(*) FROM j.issues");
	CHECK(db.One("EXECUTE counted") == "81");
	db.Freeze();
	db.Change(R"([{"add_issues": 2, "project": "DEV"}, {"delete": "SUP-3"}])");
	db.Change(StringUtil::Format(R"({"edit": "%s", "fields": {"summary": "the newest"}})", key));
	const auto first = db.Id(key), second = db.Id(db.NextKey("DEV", 1));
	CHECK(db.One("SELECT count(*) FROM j.issues") == "81"); // the deleted one, not the two new ones
	db.Remember({first, second, sup3});
	db.Forget();
	CHECK(db.One("SELECT count(*) FROM j.issues") == "82");
	auto requests = db.Requests();
	CHECK(To(requests, SEARCH).size() == 1); // ids of the search, and the remembered ones by id
	CHECK(To(requests, FETCH).size() == 1);
	CHECK(db.One("EXECUTE counted") == "82");
	CHECK(db.One("SELECT count(*) FROM two.issues") == db.One("SELECT count(id) FROM two.issues"));

	db.Forget();
	const auto some = db.Of("SELECT id FROM j.issues LIMIT 100");
	requests = db.Requests();
	CHECK(some.size() == 82);
	CHECK(std::set<string>(some.begin(), some.end()).size() == 82); // none twice
	CHECK(some.count(sup3) == 0);
	CHECK(some.count(second) == 1);
	CHECK(To(requests, SEARCH).size() == 1); // still whole issues from one page
	CHECK(To(requests, FETCH).size() == 1);
	CHECK(db.Of("SELECT key FROM j.issues WHERE summary = 'the newest' LIMIT 1") == Rows {key});
	// last: a request that this no longer needs can still arrive when the next statement runs
	CHECK(db.One("SELECT count(*) FROM (SELECT id FROM j.issues LIMIT 1)") == "1");
}

TEST_CASE("DuckDB checks the filters again: an old value is not found, the new one is", "[recent]") {
	Db db;
	const auto sup2 = db.Id("SUP-2");
	const auto old = db.One("SELECT summary FROM j.issues WHERE key = 'SUP-2'");
	const auto was = db.One("SELECT status.name FROM j.issues WHERE key = 'SUP-2'");
	db.Freeze();
	db.Change(
	    R"({"edit": "SUP-2", "fields": {"summary": "brand new", "labels": ["fresh"], "priority": {"name": "Lowest"},
	    "duedate": "2031-05-06"}})");
	db.Remember({sup2});
	const std::vector<string> found {"summary = 'brand new'",
	                                 "list_contains(labels, 'fresh')",
	                                 "priority.name = 'Lowest' AND summary = 'brand new'",
	                                 "due_date = DATE '2031-05-06'",
	                                 "summary LIKE 'brand%' AND status.name = '" + was + "'",
	                                 "due_date > DATE '2031-01-01' OR summary = 'brand new'",
	                                 "updated >= TIMESTAMPTZ '2000-01-01' AND due_date IS NOT NULL AND summary = "
	                                 "'brand new'"};
	for (auto &where : found) {
		INFO(where);
		CHECK(db.Of("SELECT id FROM j.issues WHERE " + where) == Rows {sup2});
		CHECK(db.One("SELECT count(*) FROM j.issues WHERE " + where) == "1");
	}
	CHECK(db.Of("SELECT id FROM j.issues WHERE summary = '" + StringUtil::Replace(old, "'", "''") + "'").empty());
	CHECK(db.Of("SELECT id FROM j.issues WHERE NOT list_contains(labels, 'fresh')").count(sup2) == 0);
}

TEST_CASE("jira_query reconciles the remembered issues, as only Jira knows what its JQL means", "[recent]") {
	Db db;
	const auto key = db.NextKey("DEV");
	const auto sup2 = db.Id("SUP-2"), sup3 = db.Id("SUP-3"), dev1 = db.Id("DEV-1");
	const auto in_dev = std::stoi(db.One("SELECT count(*) FROM jira_query('j', 'project = DEV')"));
	db.Freeze();
	db.Change(R"([{"add_issues": 1, "project": "DEV"}, {"edit": "SUP-2", "fields": {"labels": ["fresh"]}},
	    {"edit": "DEV-1", "fields": {"summary": "x"}}, {"delete": "SUP-3"}])");
	const auto added = db.Id(key);
	const string labelled = "SELECT id FROM jira_query('j', 'labels = fresh')";
	CHECK(db.Of(labelled).empty());
	db.Remember({added, sup2, sup3, dev1});
	CHECK(db.Of(labelled) == Rows {sup2}); // the others do not match, so they are not there
	CHECK(db.One("SELECT count(*) FROM jira_query('j', 'labels = fresh')") == "1");
	CHECK(db.One("SELECT count FROM jira_approximate_count('j', 'labels = fresh')") == "1");
	CHECK(db.One("SELECT count FROM jira_approximate_count('j', 'project = DEV')") == std::to_string(in_dev + 1));
	CHECK(db.One("SELECT count(*) FROM jira_query('j', 'project = DEV')") == std::to_string(in_dev + 1));
	CHECK(db.Of("SELECT key FROM jira_query('j', 'project = DEV ORDER BY created DESC') LIMIT 1") == Rows {key});
	CHECK(db.Of("SELECT key FROM jira_query('j', 'project = DEV ORDER BY created DESC') WHERE id = '" + added + "'") ==
	      Rows {key});
	CHECK(db.Of("SELECT id FROM jira_query('j', 'project = SUP')").count(sup3) == 0);
	// no condition and no order: the whole of the site, to which the ids can simply be added
	db.Forget();
	const auto all = db.Of("SELECT id FROM jira_query('j', '')");
	CHECK(all.count(added) == 1);
	CHECK(all.count(sup3) == 0);
	CHECK(all.size() == 81);
	for (auto &request : To(db.Requests(), SEARCH)) {
		CHECK(request.find("reconcileIssues") == string::npos);
	}
}

TEST_CASE("more than 50 remembered issues: the scans read all, jira_query reconciles the newest 50", "[recent]") {
	Db db;
	const auto first = db.NextKey("DEV");
	db.Freeze();
	db.Change(R"({"add_issues": 150, "project": "DEV"})");
	string keys;
	for (int i = 0; i < 150; i++) {
		keys += (i ? ", 'DEV-" : "'DEV-") + std::to_string(std::stoi(first.substr(4)) + i) + "'";
	}
	const auto found = db.Of("SELECT id FROM j.issues WHERE key IN (" + keys + ")"); // by key, without a search
	REQUIRE(found.size() == 150);
	const Ids added(found.begin(), found.end()); // ascending: the last is the newest
	for (size_t i = 0; i < added.size(); i++) {
		db.Remember({added[i]}, std::chrono::seconds(added.size() - i));
	}
	db.Control("config", R"({"max_id_page": 30})");
	CHECK(db.One("SELECT count(*) FROM j.issues") == "231");
	CHECK(db.One("SELECT count(id) FROM j.issues") == "231");
	CHECK(db.One("SELECT count(DISTINCT issue_id) FROM j.changelog") ==
	      Fresh("SELECT count(DISTINCT issue_id) FROM j.changelog").begin()->c_str());
	CHECK(db.Of("SELECT id FROM j.links WHERE issue_id::INTEGER > 0").size() > 0);

	const auto in_dev = db.One("SELECT count(*) FROM j.issues WHERE key LIKE 'DEV-%'");
	const auto expected = std::to_string(std::stoi(in_dev) - 100);
	db.Forget();
	CHECK(db.One("SELECT count(*) FROM jira_query('j', 'project = DEV')") == expected);
	auto searches = To(db.Requests(), SEARCH);
	REQUIRE(searches.size() > 1);
	for (auto &request : searches) { // the same on every page
		const auto at = request.find("\"reconcileIssues\":[");
		REQUIRE(at != string::npos);
		const auto list = request.substr(at, request.find(']', at) - at);
		CHECK(std::count(list.begin(), list.end(), ',') == 49);
		CHECK(list.find(added.back()) != string::npos);
		CHECK(list.find(added.front()) == string::npos);
	}
	CHECK(db.Of("SELECT id FROM jira_query('j', 'project = DEV ORDER BY created DESC')").size() ==
	      static_cast<size_t>(std::stoi(expected)));
	CHECK(db.One("SELECT count FROM jira_approximate_count('j', 'project = DEV')") == expected);
}

TEST_CASE("a remembered key is looked up, and what names no issue is left out", "[recent]") {
	Db db;
	const auto key = db.NextKey("DEV");
	const auto sup2 = db.Id("SUP-2");
	db.Freeze();
	db.Change(R"([{"add_issues": 1, "project": "DEV"}, {"edit": "SUP-2", "fields": {"labels": ["fresh"]}}])");
	const auto added = db.Id(key);
	// as jira_request will: what stands in its path
	db.Remember({StringUtil::Lower(key), "SUP-2", sup2, "NOPE-1", "not an issue", ""});
	CHECK(db.One("SELECT count(*) FROM j.issues") == "82");
	CHECK(db.Of("SELECT id FROM j.issues WHERE key LIKE 'DEV-%'").count(added) == 1);
	CHECK(db.Of("SELECT id FROM j.issues WHERE list_contains(labels, 'fresh')") == Rows {sup2});
	CHECK(db.Of("SELECT id FROM jira_query('j', 'labels = fresh')") == Rows {sup2});
	CHECK(db.One("SELECT count FROM jira_approximate_count('j', 'labels = fresh')") == "1");
}

TEST_CASE("added ids count as asked in the report of what did not come", "[recent][unread]") {
	Db db;
	const auto key = db.NextKey("DEV");
	const auto sup3 = db.Id("SUP-3");
	db.Freeze();
	db.Change(R"([{"add_issues": 1, "project": "DEV"}, {"delete": "SUP-3"}])");
	db.Remember({db.Id(key), sup3});
	const auto heard = UnreadIssues::Listen(*db.con.context);
	const auto table = TABLES[GENERATE(0, 1, 2, 3)];
	INFO(table.name);
	db.Of(Select(table, "j"));
	auto report = heard->Take();
	CHECK(report.complete);
	CHECK(report.asked == 82);
	CHECK(report.ids == std::set<string> {sup3});
	// a block of remembered ids that is never read
	db.Control("faults", "[{\"path\": \"" + string(FETCH) + "\", \"skip\": 1, \"status\": 500}]");
	CHECK(db.con.Query(Select(table, "j"))->HasError());
	CHECK_FALSE(heard->Take().complete);
	db.Control("faults", "[]");
	db.Of("SELECT count(*) FROM j.issues"); // a search alone answers for all others
	report = heard->Take();
	CHECK_FALSE(report.complete);
	CHECK(report.asked == 2); // those that were added
	CHECK(report.ids == std::set<string> {sup3});
}

TEST_CASE("whoever changed nothing, or long ago, asks what was asked before", "[recent]") {
	Db db;
	db.Control("config", R"({"max_id_page": 30})");
	db.Do("SET GLOBAL jira_max_streams = 1");
	std::vector<string> queries {"SELECT count(*) FROM j.issues",
	                             "SELECT id FROM j.issues LIMIT 5",
	                             "SELECT id FROM j.issues WHERE key = 'SUP-2'",
	                             "SELECT id FROM jira_query('j', 'project = SUP ORDER BY key') LIMIT 5",
	                             "SELECT count(*) FROM jira_query('j', 'project = SUP')",
	                             "SELECT count FROM jira_approximate_count('j', 'project = SUP')"};
	for (auto &table : TABLES) {
		queries.push_back(Select(table, "j"));
		queries.push_back(Select(table, "two"));
	}
	std::vector<Rows> before;
	for (auto &sql : queries) {
		db.Of(sql); // names and login are known from now on
		db.Forget();
		db.Of(sql);
		before.push_back(db.Requests());
	}
	CHECK(To(before[0], SEARCH).size() == 3); // ids of 81 issues, and nothing else
	CHECK(before[0].size() == 3);
	CHECK(before[1].size() == 1);
	db.Remember({"10001", "SUP-2"}, std::chrono::minutes(11));
	for (size_t i = 0; i < queries.size(); i++) {
		INFO(queries[i]);
		db.Forget();
		db.Of(queries[i]);
		CHECK(db.Requests() == before[i]);
	}
}
