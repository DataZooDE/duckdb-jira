// Whole runs of jira_sync against the mock: test/duckdb/run.sh. The SQL tests (test/sql/mock/sync_*.test) have the
// texts and the counts; here is what needs a loop: a fault at every request, and a random series of changes. What must
// hold is always the same: a run that fails leaves everything as it was, and one that says nothing special has all.
#include "jira_register.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <thread>

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;

namespace {

struct Mirror {
	string name, catalog, options, source;
	string table = "issues";

	//! What is compared. The key of a link's other end changes without this one (docs/design/sync.md, 2).
	string Columns() const {
		return table == "issues"  ? "id, key, updated, project, summary, status, labels"
		       : table == "links" ? "* EXCLUDE (linked_issue_key)"
		                          : "*";
	}
	string Key() const {
		return table == "issues" ? "key" : "issue_id";
	}
};
//! Everything, a query, one project, one that compares no ids; and the other tables.
const std::vector<Mirror> MIRRORS {
    {"whole", "j", "", "j.issues"},
    {"queried", "j", ", query := 'labels = mirror'", "jira_query('j', 'labels = mirror')"},
    {"support", "sup", "", "sup.issues"},
    {"rarely", "sup", ", query := 'labels = mirror', reconcile_every := NULL", "jira_query('sup', 'labels = mirror')"},
    {"comments", "j", "", "j.comments", "comments"},
    {"worklogs", "sup", "", "sup.worklogs", "worklogs"},
    {"changelog", "j", "", "j.changelog", "changelog"},
    {"links", "j", "", "j.links", "links"}};

struct Lake {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	Lake() : db(nullptr, Config()), con(db) {
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterCatalog(loader);
		RegisterPing(loader);
		RegisterConversionFailures(loader);
		RegisterQuery(loader);
		RegisterSync(loader);
		RegisterOptimizer(loader);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SET GLOBAL threads = 4");
		Post("reset", "{}");
		const auto url = std::getenv("JIRA_MOCK_URL");
		Do("CREATE SECRET j (TYPE jira, SITE '" + string(url ? url : "") +
		   "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		Do("ATTACH '' AS j (TYPE jira, SECRET j)");
		Do("ATTACH '' AS sup (TYPE jira, SECRET j, PROJECTS ['SUP'])");
		Do("ATTACH ':memory:' AS lake");
	}

	//! A line for each row, its values separated by |.
	string Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		string text;
		for (auto &row : duckdb_compat::FetchRows(*result)) {
			string line;
			for (auto &value : row) {
				line += (line.empty() ? "" : "|") + (value.IsNull() ? string("NULL") : value.ToString());
			}
			text += (text.empty() ? "" : "\n") + line;
		}
		return text;
	}
	void Post(const string &control, const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/" + control + "', '" + StringUtil::Replace(json, "'", "''") + "')");
	}
	static string Call(const Mirror &mirror) {
		return "SELECT coalesce(note, '') FROM jira_sync('" + mirror.catalog + "', '" + mirror.table +
		       "', target := 'lake.main." + mirror.name + "', max_delete := 1000, accept_empty := true" +
		       (mirror.table == "issues" ? ", fields := ['project', 'summary', 'status', 'labels']" : "") +
		       mirror.options + ")";
	}
	//! The note, or the text of the error.
	bool Run(const Mirror &mirror, string &text) {
		const auto result = con.Query(Call(mirror));
		if (result->HasError()) {
			text = result->GetErrorObject().RawMessage();
			return false;
		}
		text = duckdb_compat::FetchRows(*result).at(0).at(0).ToString();
		return true;
	}
	string Different(const Mirror &mirror) {
		const auto target = "SELECT " + mirror.Columns() + " FROM lake.main." + mirror.name;
		const auto source = "SELECT " + mirror.Columns() + " FROM " + mirror.source;
		return Do("SELECT " + mirror.Key() + ", x FROM ((SELECT *, 'only in Jira' AS x FROM (" + source +
		          " EXCEPT ALL " + target + ")) UNION ALL (SELECT *, 'only in the mirror' AS x FROM (" + target +
		          " EXCEPT ALL " + source + "))) ORDER BY ALL");
	}
	//! Everything that a run may change, but for the list of runs.
	string Everything(const Mirror &mirror) {
		const auto key = " WHERE target = 'main." + mirror.name + "' ";
		return Do("SELECT " + mirror.Columns() + " FROM lake.main." + mirror.name + " ORDER BY ALL") + "\n--\n" +
		       Do("FROM lake._jira.sync_state" + key + "ORDER BY ALL") + "\n--\n" +
		       Do("FROM lake._jira.sync_issues" + key + "ORDER BY ALL");
	}
};

} // namespace

TEST_CASE("a fault at any request of a run: the mirror is as it was, or right", "[sync_run][faults]") {
	Lake lake;
	// what a run has to do: an edit, a new one, a deleted one, one that no search lists, one that left the query
	const string changes = R"([{"edit": "SUP-1", "fields": {"summary": "Not yet"}},
	    {"add_issues": 1, "project": "SUP"}, {"edit": "SUP-41", "fields": {"labels": ["mirror"]}}, {"delete": "SUP-2"},
	    {"edit": "SUP-3", "fields": {"labels": []}}, {"add_comment": "SUP-1"}, {"delete_worklog": "SUP-1"},
	    {"add_worklog": "SUP-3"}, {"delete_link": "SUP-1", "to": "SUP-3"}, {"unlist": ["SUP-4"]}])";
	const string labels =
	    R"([{"edit": "SUP-1", "fields": {"labels": ["mirror"]}}, {"edit": "SUP-2", "fields": {"labels": ["mirror"]}},
	    {"edit": "SUP-3", "fields": {"labels": ["mirror"]}}, {"edit": "SUP-4", "fields": {"labels": ["mirror"]}},
	    {"add_worklog": "SUP-1"}, {"add_link": "SUP-1", "to": "SUP-3"}, {"add_link": "SUP-2", "to": "SUP-3"}])";
	const std::vector<string> faults = {R"("status": 500)",
	                                    R"("status": 503, "headers": {"Retry-After": "0"})",
	                                    R"("cut": 30)",
	                                    R"("html": "<html>Log in</html>")",
	                                    R"("drop": "after")",
	                                    R"("headers": {"X-AACCOUNTID": "712020:a0000002"})",
	                                    R"("headers": {"X-AACCOUNTID": ""})",
	                                    R"("revoke": true)",
	                                    R"("no_date": true)",
	                                    R"("omit": ["10033", "10082"])",
	                                    R"("do": {"hide_projects": ["SUP"]})",
	                                    R"("do": {"delete": "SUP-1"})",
	                                    R"("do": {"edit": "SUP-1", "fields": {"summary": "Meanwhile"}})"};
	// some 600 runs take 10 minutes: every fourth by default, of each mirror and fault others; JIRA_ALL_FAULTS=1 takes
	// all
	const size_t step = std::getenv("JIRA_ALL_FAULTS") ? 1 : 4;
	size_t start = 0;
	for (auto &mirror : MIRRORS) {
		size_t failed = 0, worked = 0;
		for (auto &fault : faults) {
			bool reached = true;
			for (size_t skip = start++ % step; reached; skip += step) {
				INFO(mirror.name + ", request " + std::to_string(skip) + ": " + fault);
				REQUIRE(skip < 30);
				lake.Post("reset", "{}");
				lake.Post("change", labels);
				lake.Do("DROP TABLE IF EXISTS lake.main." + mirror.name);
				string text;
				REQUIRE(lake.Run(mirror, text));
				lake.Post("change", changes);
				const auto before = lake.Everything(mirror);
				lake.Post("faults", R"([{"path": "/rest/api/3/", "skip": )" + std::to_string(skip) + ", " + fault +
				                        R"(}, {"path": "/rest/api/3/never"}])");
				lake.Do("SELECT jira_mock('DELETE', '/__mock/requests')");
				const bool ok = lake.Run(mirror, text);
				// the request with the fault was sent, or the run has fewer
				reached = std::stoull(
				              lake.Do("SELECT count(*) FROM (SELECT unnest(string_split(jira_mock('GET', "
							          "'/__mock/requests'), '\"path\"')) AS p) WHERE p LIKE '%/rest/api/3/%'")) > skip;
				INFO(text);
				(ok ? worked : failed)++;
				if (!ok) {
					CHECK(lake.Everything(mirror) == before);
					CHECK(lake.Do("SELECT count(*) FROM lake._jira.sync_state WHERE run_id IS NOT NULL OR "
					              "running_since IS NOT NULL") == "0");
					CHECK(lake.Do("SELECT error FROM lake._jira.sync_runs ORDER BY finished DESC LIMIT 1") != "");
				} else if (text.find("the next run reads") == string::npos && fault.find("\"do\"") == string::npos) {
					lake.Post("faults", "[]");
					lake.Post("change", R"({"unlist": []})");
					CHECK(lake.Different(mirror) == (mirror.name == "rarely"
					                                     ? lake.Do("SELECT key, 'only in the "
														           "mirror' FROM lake.main.rarely WHERE id = '10034'")
														 : ""));
				}
				// nothing is lost for good: the next undisturbed run has it all
				if (fault.find("revoke") == string::npos) {
					lake.Post("faults", "[]");
					lake.Post("change", R"([{"unlist": []}, {"hide_projects": []}])");
					INFO("the run after it");
					REQUIRE(lake.Run(mirror, text));
					if (mirror.name != "rarely") {
						CHECK(lake.Different(mirror) == "");
					}
				}
			}
		}
		INFO(mirror.name);
		CHECK(failed > 20 / step);
		CHECK(worked > 20 / step);
	}
}

TEST_CASE("after a random series of changes a mirror equals its table", "[sync_run][random]") {
	const auto given = std::getenv("JIRA_FUZZ_SEED");
	const auto rounds_given = std::getenv("JIRA_FUZZ_ROUNDS");
	const unsigned seed = !given                      ? 20261225
	                      : string(given) == "random" ? std::random_device {}()
	                                                  : static_cast<unsigned>(std::stoul(given));
	const int rounds = 10 * (rounds_given ? std::stoi(rounds_given) : 1);
	std::cout << "random series: JIRA_FUZZ_SEED=" << seed << std::endl;
	std::mt19937 random(seed);
	const auto below = [&](size_t n) {
		return static_cast<size_t>(random() % n);
	};
	Lake lake;
	std::map<string, bool> unsure; // the last run said that the next one reads something again
	size_t failed = 0, noted = 0;
	for (int round = 0; round < rounds; round++) {
		std::vector<string> keys;
		for (auto &key : StringUtil::Split(lake.Do("SELECT key FROM j.issues ORDER BY id"), '\n')) {
			keys.push_back(key);
		}
		const auto any = [&] {
			const auto at = below(keys.size());
			const auto key = keys[at];
			keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(at)); // each is changed once in a round
			return "\"" + key + "\"";
		};
		string changes, unlisted;
		const auto change = [&](const string &json) {
			changes += (changes.empty() ? "" : ", ") + json;
		};
		for (size_t i = below(8); i > 0; i--) {
			const auto text = "\"Round " + std::to_string(round) + "." + std::to_string(i) + "\"";
			switch (below(12)) {
			case 0:
				change("{\"delete\": " + any() + "}");
				break;
			case 1:
				change("{\"add_issues\": " + std::to_string(1 + below(3)) + ", \"project\": \"" +
				       (below(2) ? "SUP" : "DEV") + "\"}");
				break;
			case 2:
				change("{\"move\": " + any() + ", \"to\": \"" + (below(2) ? "SUP" : "DEV") + "\"}");
				break;
			case 3:
				change("{\"add_comment\": " + any() + "}");
				break;
			case 4:
				change("{\"edit\": " + any() + ", \"fields\": {\"labels\": []}}");
				break;
			case 5:
				change("{\"add_worklog\": " + any() + "}");
				break;
			case 6:
				change("{\"add_link\": " + any() + ", \"to\": " + any() + "}");
				break;
			case 7: {
				const auto key = any();
				change("{\"add_comment\": " + key + ", \"count\": 2}, {\"delete_comment\": " + key + "}");
				break;
			}
			default:
				change("{\"edit\": " + any() + ", \"fields\": {\"summary\": " + text + ", \"labels\": [\"mirror\"]}}");
			}
		}
		if (below(3) == 0) {
			unlisted = any() + ", " + any();
		}
		INFO("seed " + std::to_string(seed) + ", round " + std::to_string(round) + ": " + changes + "; unlisted " +
		     unlisted);
		lake.Post("change", "[" + changes + (changes.empty() ? "" : ", ") + "{\"unlist\": [" + unlisted + "]}]");

		for (auto &mirror : MIRRORS) {
			// an omitted issue must be one that the mirror has or could have
			const auto id =
			    lake.Do("SELECT id FROM j.issues ORDER BY updated DESC, id LIMIT 1 OFFSET " + std::to_string(below(6)));
			const std::vector<string> faults = {R"("status": 500)",
			                                    R"("cut": 25)",
			                                    R"("headers": {"X-AACCOUNTID": ""})",
			                                    R"("status": 503, "headers": {"Retry-After": "0"})",
			                                    R"("times": 1, "omit": [")" + id + R"("])",
			                                    R"("times": 2, "omit": [")" + id + R"("])",
			                                    R"("times": 9, "omit": [")" + id + R"("])"};
			string fault;
			const bool exists = round > 0;
			if (exists && below(2) == 0) {
				fault = R"([{"path": "/rest/api/3/", "skip": )" + std::to_string(below(4)) + ", " +
				        faults[below(faults.size())] + "}]";
			}
			INFO(mirror.name + ", fault " + fault);
			const auto before = exists ? lake.Everything(mirror) : string();
			if (!fault.empty()) {
				lake.Post("faults", fault);
			}
			string text;
			const bool ok = lake.Run(mirror, text);
			lake.Post("faults", "[]");
			INFO(text);
			if (!ok) {
				failed++;
				REQUIRE_FALSE(fault.empty());
				REQUIRE(lake.Everything(mirror) == before);
				unsure[mirror.name] = true;
				continue;
			}
			// a history that Jira leaves out twice looks like one without changes (J-79)
			const bool again = (mirror.table == "changelog" && fault.find("omit") != string::npos) ||
			                   text.find("the next run reads") != string::npos;
			noted += again;
			unsure[mirror.name] = again;
		}
		lake.Post("change", R"({"unlist": []})");
		for (auto &mirror : MIRRORS) {
			INFO(mirror.name);
			if (mirror.name == "rarely") {
				continue; // deleted ones wait for a refresh
			}
			if (unsure[mirror.name]) {
				string text;
				REQUIRE(lake.Run(mirror, text));
				CHECK(text.find("the next run reads") == string::npos);
			}
			REQUIRE(lake.Different(mirror) == "");
		}
	}
	const auto &rarely = MIRRORS[3];
	const auto extra = lake.Do(
	    "SELECT count(*) FROM lake.main.rarely WHERE id IN (SELECT id FROM j.issues) AND id NOT IN (SELECT id FROM " +
	    rarely.source + ")");
	string text;
	REQUIRE(lake.Run(rarely, text)); // if the last one failed
	CHECK(lake.Do("SELECT count(*) FROM lake.main.rarely m JOIN j.issues i USING (id) WHERE m.updated <> i.updated OR "
	              "m.summary <> i.summary") == "0");
	INFO(extra);
	lake.Do("UPDATE lake._jira.sync_state SET last_refresh = NULL");
	REQUIRE(lake.Run(rarely, text));
	CHECK(lake.Different(rarely) == "");
	std::cout << rounds << " rounds, " << failed << " runs failed, " << noted << " left something to the next one"
	          << std::endl;
	CHECK(failed > 5);
	CHECK(noted > 0);
}

TEST_CASE("a run that lost its claim or was cancelled changes nothing", "[sync_run][cancel]") {
	Lake lake;
	auto &mirror = MIRRORS[0];
	string text;
	REQUIRE(lake.Run(mirror, text));
	lake.Post("change", R"([{"edit": "SUP-1", "fields": {"summary": "Not yet"}}, {"delete": "SUP-2"}])");
	const auto rows = [&] {
		return lake.Do("SELECT " + MIRRORS[0].Columns() + " FROM lake.main.whole ORDER BY ALL");
	};
	const auto before = rows();
	// the last question of a run
	lake.Post("faults", R"([{"path": "/rest/api/3/project/search", "delay_ms": 1500}])");
	Connection other(lake.db);
	const auto in_the_middle = [&](const std::function<void()> &act) {
		lake.Do("SELECT jira_mock('DELETE', '/__mock/requests')"); // first: the thread must not see the run before
		std::thread thread([&] {
			const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (std::chrono::steady_clock::now() < until) {
				const auto log = other.Query("SELECT jira_mock('GET', '/__mock/requests') LIKE '%project/search%'");
				if (!log->HasError() && duckdb_compat::FetchRows(*log).at(0).at(0).GetValue<bool>()) {
					act();
					return;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
		});
		const bool ok = lake.Run(mirror, text);
		thread.join();
		return ok;
	};

	CHECK_FALSE(in_the_middle([&] { lake.con.Interrupt(); }));
	CHECK_THAT(text, ContainsSubstring("nterrupt"));
	CHECK(rows() == before);
	CHECK(lake.Do("SELECT running_since, run_id FROM lake._jira.sync_state") == "NULL|NULL");
	CHECK(lake.Do("SELECT count(*) FROM lake._jira.sync_runs WHERE NOT committed") == "1");

	lake.Post("faults", R"([{"path": "/rest/api/3/project/search", "delay_ms": 1500}])");
	string taken = "not tried"; // the error of the other run's claim
	CHECK_FALSE(in_the_middle([&] {
		const auto result = other.Query("UPDATE lake._jira.sync_state SET run_id = 'theirs'");
		taken = result->HasError() ? result->GetError() : "";
	}));
	CHECK(taken == "");
	CHECK(text ==
	      "jira_sync: another run has taken over lake.main.whole, as this one gave no sign of life for 3 hours");
	CHECK(rows() == before);
	CHECK(lake.Do("SELECT running_since IS NOT NULL, run_id FROM lake._jira.sync_state") == "true|theirs");

	lake.Do("UPDATE lake._jira.sync_state SET running_since = NULL");
	REQUIRE(lake.Run(mirror, text));
	CHECK(lake.Different(mirror) == "");
}
