// The store of jira_sync (jira_sync_store.hpp): claim, state, and what a run changes in the target, on a real DuckDB.
// Nothing here asks Jira. Hidden, because they need more than the build has:
//   [ducklake]  JIRA_TEST_EXTENSIONS=<directory of ducklake.duckdb_extension and parquet.duckdb_extension>
//   [memory]    a million issues; prints how much memory they took
#include "jira_register.hpp"
#include "jira_sync_store.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#ifndef _WIN32
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if DATAZOO_HTTP_DUCKDB_2
#include "duckdb_static_extension.h"
extern "C" int32_t duckdb_extension_loadable_extensions_describe(duckdb_extension_descriptor *descriptor);
#endif

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::Equals;
using Catch::Matchers::StartsWith;
using Millis = std::chrono::milliseconds;

namespace {

const int64_t MINUTE = 60LL * 1000000, HOUR = 60 * MINUTE;
const int64_t DAY_OF_TESTS = 1799139600LL * 1000000; // 2027-01-05 09:00 UTC

//! A directory of its own, gone at the end.
struct Folder {
	std::filesystem::path path;

	Folder() {
		static std::atomic<int> next {0};
		const auto name = "jira_store_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		path = std::filesystem::temp_directory_path() / (name + "_" + std::to_string(next++));
		std::filesystem::create_directories(path);
	}
	~Folder() {
		std::error_code ignored;
		std::filesystem::remove_all(path, ignored);
	}
	string File(const string &name) const {
		return (path / name).string();
	}
};

string TextOf(QueryResult &result) {
	string text;
	for (auto &row : duckdb_compat::FetchRows(result)) {
		string line;
		for (auto &value : row) {
			line += (line.empty() ? "" : "|") + (value.IsNull() ? string("NULL") : value.ToString());
		}
		text += (text.empty() ? "" : "\n") + line;
	}
	return text;
}

struct Database {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		config.SetOptionByName("allow_unsigned_extensions", Value(true));
		return &config;
	}
	Database() : db(nullptr, Config()), con(db) {
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSync(loader);
	}
	//! A line for each row, its values separated by |.
	string Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		return TextOf(*result);
	}
	string ErrorOf(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetError() : "";
	}
};

//! Does something when the internal connection begins its n-th statement, counted from now.
struct AtStatement : public ClientContextState {
	int left;
	std::function<void()> act;

	AtStatement(int n, std::function<void()> act_p) : left(n), act(std::move(act_p)) {
	}
	void QueryBegin(ClientContext &) override {
		if (--left == 0) {
			act();
		}
	}
};

SyncTarget In(const string &db, const string &schema = "main", const string &table = "issues") {
	SyncTarget target;
	target.db = db;
	target.schema = schema;
	target.table = table;
	return target;
}

SyncColumn Column(const string &name, const string &type = "VARCHAR", bool gone = false) {
	return {name, name, type, gone};
}

const std::vector<SyncColumn> OF_ISSUES = {Column("id"), Column("key"), Column("updated", "TIMESTAMP WITH TIME ZONE"),
                                           Column("summary")};

ApplyPlan PlanFor(bool full, std::vector<SyncColumn> columns = OF_ISSUES, SyncTable table = SyncTable::ISSUES) {
	ApplyPlan plan;
	plan.kind = {full, false, !full, ""};
	plan.binding.site = "acme.atlassian.net";
	plan.binding.user = "5b10a2844c20165700ede21g";
	plan.binding.table = table;
	plan.binding.adf = false;
	plan.binding.all_fields = true;
	plan.binding.columns = columns;
	plan.columns.columns = std::move(columns);
	plan.state = {DAY_OF_TESTS, DAY_OF_TESTS, DAY_OF_TESTS, 0};
	plan.project_keys = {{"100", "SUP"}};
	return plan;
}

void AcceptAll(const StoredMirror &) {
}

//! One run, on connections of its own.
struct Run {
	Connection caller;
	Internal sql;
	SyncStore store;
	SyncTarget target;
	RunRecord record;

	Run(Database &db, const string &run_id, SyncTarget target_p = In("lake"), Millis renew_every = Millis(3600000))
	    : caller(db.db), sql(*caller.context), store(*caller.context, sql, target_p, renew_every), target(target_p) {
		record.run_id = run_id;
		record.mode = "incremental";
		record.deletes_by = "reconcile";
	}
	StoredMirror Claim() {
		return store.Claim(record.run_id, AcceptAll);
	}
	//! The text of the refusal, "" if the claim was given.
	string Refusal() {
		return ErrorIn([&] { Claim(); });
	}
	static string ErrorIn(const std::function<void()> &act) {
		try {
			act();
		} catch (const std::exception &error) {
			return ErrorData(error).RawMessage();
		}
		return "";
	}
	string ApplyError(const ApplyPlan &plan) {
		return ErrorIn([&] { store.Apply(plan, record); });
	}
	void Fill(const string &table, const string &values) {
		if (!values.empty()) {
			sql.Run("INSERT INTO " + table + " VALUES " + values);
		}
	}
	//! ids with the text of their summary: read, and they came.
	void Read(const std::vector<std::pair<string, string>> &issues) {
		for (auto &issue : issues) {
			const auto id = jira::Literal(issue.first);
			Fill(READ_ROWS,
			     "(" + id + ", 'SUP-' || " + id + ", '2027-01-05 08:00:00+00', " + jira::Literal(issue.second) + ")");
			Fill(READ_ISSUES, "(" + id + ", '100', '2027-01-05 08:00:00+00')");
		}
	}
	void At(int statement, std::function<void()> act) {
		States().Insert("at", make_shared_ptr<AtStatement>(statement, std::move(act)));
	}
	void Undisturbed() {
		States().Remove("at");
	}

private:
	RegisteredStateManager &States() {
		return *sql.Context().registered_state;
	}
};

//! A whole run that reads these issues; the counts as text.
string Load(Database &db, const string &run_id, bool full, const std::vector<std::pair<string, string>> &issues,
            const string &gone = "", const string &again = "", SyncTarget target = In("lake")) {
	Run run(db, run_id, target);
	run.Claim();
	const auto plan = PlanFor(full);
	run.store.Stage(plan.columns);
	run.Read(issues);
	run.Fill(GONE_ISSUES, gone);
	run.Fill(READ_AGAIN, again);
	const auto counts = run.store.Apply(plan, run.record);
	return "inserted " + std::to_string(counts.inserted) + ", updated " + std::to_string(counts.updated) +
	       ", unchanged " + std::to_string(counts.unchanged) + ", left " + std::to_string(counts.left_query) +
	       ", deleted " + std::to_string(counts.deleted) + ", restored " + std::to_string(counts.restored);
}

const char *const MIRROR = "SELECT id, summary FROM lake.main.issues ORDER BY id, summary";
const char *const COVERED = "SELECT issue_id, project_id, read_again FROM lake._jira.sync_issues ORDER BY ALL";
const char *const CLAIMS = "SELECT count(*) FROM lake._jira.sync_state WHERE running_since IS NOT NULL OR "
                           "run_id IS NOT NULL OR alive_at IS NOT NULL";
const char *const TABLES = "SELECT string_agg(schema_name || '.' || table_name, ' ' ORDER BY schema_name DESC, "
                           "table_name) FROM duckdb_tables() WHERE database_name = 'lake'";
const char *const ALL_TABLES = "main.issues _jira.sync_issues _jira.sync_runs _jira.sync_state";

//! A literal; without icu DuckDB does not calculate with such times.
string Ago(int64_t span) {
	return Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp().value - span)).ToSQLString();
}

//! As if the last sign of life of the run had been so long ago.
void Silence(Database &db, int64_t span) {
	db.Do("UPDATE lake._jira.sync_state SET alive_at = " + Ago(span) + ", running_since = " + Ago(span));
}

const char *const TAKEN_OVER = "jira_sync: another run has taken over lake.main.issues, as this one gave no sign of "
                               "life for 3 hours";

} // namespace

// --- the claim

TEST_CASE("the first run claims, writes the mirror and its state, and gives the claim back", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run run(db, "r1");
	const auto stored = run.Claim();
	CHECK_FALSE(stored.exists);
	CHECK(stored.rows_now == -1);
	CHECK(db.Do("SELECT target, run_id, running_since = alive_at, alive_at > " + Ago(MINUTE) +
	            " FROM lake._jira.sync_state") == "main.issues|r1|true|true");
	CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_runs") == "0");

	auto plan = PlanFor(true);
	run.store.Stage(plan.columns);
	run.Read({{"1", "one"}, {"2", "two"}});
	run.record.mode = "full";
	run.record.rows_read = 2;
	run.record.note = "a note";
	const auto counts = run.store.Apply(plan, run.record);
	CHECK(counts.inserted == 2);
	CHECK(run.record.counts.inserted == 2);
	CHECK(db.Do(MIRROR) == "1|one\n2|two");
	CHECK(db.Do(COVERED) == "1|100|false\n2|100|false");
	CHECK(db.Do(CLAIMS) == "0");
	CHECK(db.Do(TABLES) == ALL_TABLES);
	CHECK(db.Do("SELECT run_id, target, mode, committed, rows_read, inserted, updated, unchanged, left_query, deleted, "
	            "restored, deletes_by, watermark = '2027-01-05 09:00:00+00', error, note, started <= finished FROM "
	            "lake._jira.sync_runs") == "r1|main.issues|full|true|2|2|0|0|0|0|0|reconcile|true|NULL|a note|true");
	run.store.Release(run.record, "too late"); // there is nothing to release
	CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_runs") == "1");
}

TEST_CASE("the next run finds the state as it was stored, also under another name of the database", "[store]") {
	Folder folder;
	auto plan = PlanFor(true, {Column("id"),
	                           Column("key"),
	                           Column("updated", "TIMESTAMP WITH TIME ZONE"),
	                           {"say \"it's\"", "customfield_10001", "STRUCT(a INTEGER)", false}});
	plan.binding.query = "summary ~ \"it's\"";
	plan.binding.all_fields = false;
	plan.binding.adf = true;
	plan.binding.project_ids = {"100", "200"};
	plan.binding.project_keys = {"SUP", "D\xC3\x84V"};
	plan.project_keys = {{"100", "SUP"}, {"200", "D\xC3\x84V"}, {"300", "OLD"}};
	plan.state = {DAY_OF_TESTS + 1, DAY_OF_TESTS - HOUR, NO_TIME, 77};
	{
		Database db;
		db.Do("ATTACH '" + folder.File("m.db") + "' AS lake");
		Run run(db, "r1");
		run.Claim();
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('1', 'SUP-1', now(), {'a': 1})");
		run.Fill(READ_ISSUES, "('1', '100', now())");
		run.store.Apply(plan, run.record);
	}
	Database db;
	db.Do("ATTACH '" + folder.File("m.db") + "' AS other");
	Run run(db, "r2", In("other", "MAIN", "Issues"));
	const auto stored = run.Claim();
	REQUIRE(stored.exists);
	CHECK(stored.generation == 1);
	CHECK(stored.rows_now == 1);
	CHECK(stored.binding.site == plan.binding.site);
	CHECK(stored.binding.user == plan.binding.user);
	CHECK(stored.binding.table == SyncTable::ISSUES);
	CHECK(stored.binding.query == plan.binding.query);
	CHECK(stored.binding.project_ids == plan.binding.project_ids);
	CHECK(stored.binding.project_keys == plan.binding.project_keys);
	CHECK(stored.binding.adf);
	CHECK_FALSE(stored.binding.all_fields);
	CHECK(stored.project_keys == plan.project_keys);
	CHECK(stored.state.watermark == DAY_OF_TESTS + 1);
	CHECK(stored.state.last_reconcile == DAY_OF_TESTS - HOUR);
	CHECK(stored.state.last_refresh == NO_TIME);
	CHECK(stored.state.rows == 1); // counted, not what the plan says
	REQUIRE(stored.binding.columns.size() == 4);
	auto &column = stored.binding.columns[3];
	CHECK(column.name == "say \"it's\"");
	CHECK(column.field_id == "customfield_10001");
	CHECK(column.type == "STRUCT(a INTEGER)");
	CHECK_FALSE(column.gone);
	std::string error;
	CHECK(SameSource(stored.binding, plan.binding, "t", error));
}

TEST_CASE("a refused first run leaves nothing behind", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	const auto nothing = [&] {
		return db.Do("SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'lake' AND schema_name = '_jira'") ==
		       "0";
	};
	SECTION("by the caller") {
		Run run(db, "r1");
		CHECK_THROWS_AS(run.store.Claim("r1", [](const StoredMirror &) { throw std::invalid_argument("no conflict"); }),
		                std::invalid_argument);
		run.store.Release(run.record, "no conflict");
		CHECK(nothing());
		CHECK(run.Refusal().empty()); // and nothing is in the way
	}
	SECTION("a foreign table") {
		db.Do("CREATE TABLE lake.main.issues AS SELECT 'mine' AS id");
		Run run(db, "r1");
		CHECK(run.Refusal() == "jira_sync: lake.main.issues exists and is not a mirror (it is not in "
		                       "lake._jira.sync_state); choose another target, or drop it yourself");
		CHECK(db.Do("FROM lake.main.issues") == "mine");
		CHECK(nothing());
	}
	SECTION("a name with the word that a conflict is known by") {
		db.Do("CREATE TABLE lake.main.conflicts AS SELECT 'mine' AS id");
		Run run(db, "r1", In("lake", "main", "conflicts"));
		CHECK_THAT(run.Refusal(), ContainsSubstring("lake.main.conflicts exists and is not a mirror"));
		Run other(db, "r2", In("lake", "conflict"));
		CHECK_THAT(other.Refusal(), ContainsSubstring("Schema with name conflict does not exist"));
		CHECK(nothing());
	}
#ifdef __linux__
	SECTION("no thread to be had") {
		if (geteuid() != 0) { // whom the limit does not hold
			Run run(db, "r1");
			rlimit before {};
			REQUIRE(getrlimit(RLIMIT_NPROC, &before) == 0);
			auto none = before;
			none.rlim_cur = 1;
			REQUIRE(setrlimit(RLIMIT_NPROC, &none) == 0);
			const auto refusal = run.Refusal();
			setrlimit(RLIMIT_NPROC, &before);
			CHECK_FALSE(refusal.empty());
			CHECK(nothing());
			Run next(db, "r2");
			CHECK(next.Refusal().empty());
		}
	}
#endif
	SECTION("a view") {
		db.Do("CREATE VIEW lake.main.issues AS SELECT 'mine' AS id");
		Run run(db, "r1");
		CHECK_THAT(run.Refusal(), ContainsSubstring("View with name \"issues\" already exists"));
		CHECK(db.Do("FROM lake.main.issues") == "mine");
		CHECK(nothing());
	}
	SECTION("a schema that is not there") {
		Run run(db, "r1", In("lake", "mart"));
		CHECK_THAT(run.Refusal(), ContainsSubstring("Schema with name mart does not exist"));
		CHECK(nothing());
	}
	SECTION("a table of the state itself") {
		Run run(db, "r1", In("lake", "_jira", "sync_state"));
		CHECK_THAT(run.Refusal(), ContainsSubstring("is not a mirror"));
		CHECK(nothing());
	}
}

TEST_CASE("a temporary target is refused", "[store]") {
	Database db;
	for (auto &name : {"temp", "TEMP"}) {
		Run run(db, "r1", In(name));
		CHECK(run.Refusal() == "jira_sync: the target must not be temporary: the next run could not find it");
	}
}

TEST_CASE("a target that is claimed is refused, with the line that frees it", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS \"my lake\"");
	Run first(db, "5f0c", In("my lake"));
	REQUIRE(first.Refusal().empty());
	db.Do("UPDATE \"my lake\"._jira.sync_state SET running_since = '2027-01-05 02:00:00.123+00'");
	const string free = "UPDATE \"my lake\"._jira.sync_state SET running_since = NULL WHERE target = 'main.issues'";
	Run second(db, "77", In("my lake"));
	CHECK(second.Refusal() ==
	      "jira_sync: another run on my lake.main.issues is in progress (run 5f0c, since 2027-01-05 02:00:00+00). If "
	      "it was killed, it is given up 3 hours after its last sign of life, or now: " +
	          free);
	db.Do(free);
	CHECK(second.Refusal().empty());
}

TEST_CASE("a claim is given up 3 hours after its last sign of life, however long it has been running", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run first(db, "r1");
	REQUIRE(first.Refusal().empty());
	Run second(db, "r2");
	Silence(db, 3 * HOUR - MINUTE);
	CHECK_THAT(second.Refusal(), ContainsSubstring("is in progress (run r1,"));
	db.Do("UPDATE lake._jira.sync_state SET running_since = " + Ago(9 * HOUR));
	CHECK_THAT(second.Refusal(), ContainsSubstring("is in progress (run r1,"));
	Silence(db, 3 * HOUR);
	CHECK(second.Refusal().empty());
	CHECK(db.Do("SELECT run_id, running_since > " + Ago(MINUTE) + " FROM lake._jira.sync_state") == "r2|true");
}

TEST_CASE("a sign of life from a clock that is far ahead does not block for ever", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run first(db, "r1"), second(db, "r2");
	REQUIRE(first.Refusal().empty());
	Silence(db, -365 * 24 * HOUR);
	CHECK(second.Refusal().empty());
}

TEST_CASE("of runs that claim the same target at once one gets it", "[store][concurrent]") {
	for (int round = 0; round < 15; round++) {
		Database db;
		db.Do("ATTACH ':memory:' AS lake");
		const bool is_first_run = round % 3 != 0;
		if (!is_first_run) {
			Load(db, "r0", true, {{"0", "zero"}});
		}
		std::vector<std::unique_ptr<Run>> runs;
		for (int i = 0; i < 4; i++) {
			runs.emplace_back(new Run(db, "r" + std::to_string(i + 1)));
		}
		std::vector<string> refusals(runs.size());
		std::vector<std::thread> threads;
		std::atomic<bool> go {false};
		for (size_t i = 0; i < runs.size(); i++) {
			threads.emplace_back([&, i] {
				while (!go) {
				}
				refusals[i] = runs[i]->Refusal();
			});
		}
		go = true;
		for (auto &thread : threads) {
			thread.join();
		}
		size_t winners = 0;
		for (size_t i = 0; i < runs.size(); i++) {
			INFO(refusals[i]);
			if (refusals[i].empty()) {
				winners++;
				CHECK(db.Do("SELECT run_id FROM lake._jira.sync_state") == runs[i]->record.run_id);
				const auto plan = PlanFor(is_first_run);
				runs[i]->store.Stage(plan.columns);
				runs[i]->Read({{"1", runs[i]->record.run_id}});
				CHECK(runs[i]->ApplyError(plan).empty());
			} else {
				CHECK((refusals[i].find("is in progress") != string::npos ||
				       refusals[i].find("at the same moment") != string::npos));
			}
		}
		CHECK(winners == 1);
		CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_state") == "1");
	}
}

TEST_CASE("first runs on different targets of a new database do not get in each other's way", "[store][concurrent]") {
	for (int round = 0; round < 10; round++) {
		Database db;
		db.Do("ATTACH ':memory:' AS lake");
		std::vector<std::thread> threads;
		std::vector<string> errors(4);
		for (size_t i = 0; i < errors.size(); i++) {
			threads.emplace_back([&, i] {
				errors[i] = Run::ErrorIn([&] {
					const auto name = std::to_string(i);
					Load(db, "r" + name, true, {{name, name}}, "", "", In("lake", "main", "t" + name));
				});
			});
		}
		for (auto &thread : threads) {
			thread.join();
		}
		for (auto &error : errors) {
			CHECK(error.empty());
		}
		CHECK(db.Do("SELECT count(*), count(DISTINCT target) FROM lake._jira.sync_state") == "4|4");
	}
}

TEST_CASE("a claim that another transaction holds is refused", "[store][concurrent]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r1", true, {{"1", "one"}});
	db.Do("BEGIN");
	db.Do("UPDATE lake._jira.sync_state SET run_id = 'r2'");
	Run run(db, "r3");
	CHECK(run.Refusal() ==
	      "jira_sync: another run claimed lake.main.issues at the same moment; try again when it ends");
	db.Do("ROLLBACK");
	CHECK(run.Refusal().empty());
}

TEST_CASE("a run is refused inside a transaction", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	db.Do("BEGIN");
	CHECK_THAT(db.ErrorOf("CALL jira_sync('j', 'issues', target := 'lake.main.issues')"),
	           ContainsSubstring("jira_sync commits on its own; run it outside BEGIN ... COMMIT"));
	CHECK_THAT(db.ErrorOf("CALL jira_sync('j', 'issues', target := 'lake.main.issues')"),
	           !ContainsSubstring("another run"));
	db.Do("ROLLBACK");

	// nor does the store begin where something is open: DuckDB gives that up as a whole
	Run run(db, "r1");
	run.sql.Run("BEGIN");
	run.sql.Run("CREATE TABLE lake.main.open_work (i INTEGER)");
	CHECK_THAT(run.Refusal(), ContainsSubstring("within a transaction"));
	run.store.Release(run.record, "x");
	run.sql.RunToTheEnd("ROLLBACK");
	CHECK(db.Do(TABLES) == "NULL");
	CHECK(run.Refusal().empty());
}

// --- renewing it

TEST_CASE("the claim is renewed while a query runs", "[store][renew]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run run(db, "r1", In("lake"), Millis(20));
	run.Claim();
	const auto first = db.Do("SELECT alive_at FROM lake._jira.sync_state");
	run.sql.Run("SELECT count(*) FROM range(400000000) t(i) WHERE hash(i) % 2 = 0");
	CHECK(db.Do("SELECT alive_at > '" + first +
	            "'::TIMESTAMPTZ, running_since < alive_at FROM "
	            "lake._jira.sync_state") == "true|true");
	run.store.CheckClaim();
	const auto plan = PlanFor(true);
	run.store.Stage(plan.columns);
	run.Read({{"1", "one"}});
	CHECK(run.ApplyError(plan).empty());
	std::this_thread::sleep_for(Millis(100));
	CHECK(db.Do(CLAIMS) == "0"); // and not renewed any more
}

TEST_CASE("a run whose claim was taken over is stopped in the middle of a query", "[store][renew]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run run(db, "r1", In("lake"), Millis(50));
	run.Claim();
	run.store.CheckClaim();
	std::atomic<bool> stopped {false};
	std::thread other([&] {
		std::this_thread::sleep_for(Millis(300));
		Connection con(db.db);
		bool done = false;
		for (int i = 0; i < 1000 && !done; i++) { // the run renews the same row
			done = !con.Query("UPDATE lake._jira.sync_state SET run_id = 'r2'")->HasError();
		}
		for (int i = 0; i < 200 && !stopped; i++) {
			std::this_thread::sleep_for(Millis(100));
		}
		if (!stopped) { // the store did not do it: the query would take days
			run.caller.Interrupt();
		}
	});
	const auto start = std::chrono::steady_clock::now();
	const auto error =
	    Run::ErrorIn([&] { run.sql.Run("SELECT count(*) FROM range(1000000000000) t(i) WHERE hash(i) % 2 = 0"); });
	stopped = true;
	other.join();
	CHECK_THAT(error, ContainsSubstring("Interrupted"));
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(15));
	CHECK(Run::ErrorIn([&] { run.store.CheckClaim(); }) == TAKEN_OVER);
	const auto plan = PlanFor(true);
	CHECK(run.ApplyError(plan) == TAKEN_OVER);

	run.store.Release(run.record, TAKEN_OVER);
	CHECK(db.Do("SELECT run_id, running_since IS NOT NULL FROM lake._jira.sync_state") == "r2|true");
	CHECK(db.Do("SELECT run_id, committed, error FROM lake._jira.sync_runs") == "r1|false|" + string(TAKEN_OVER));
	CHECK(run.sql.One("SELECT 1").ToString() == "1"); // nobody interrupts the connection any more
}

// --- two runs, one target

TEST_CASE("a run that lost its claim changes nothing, whether the other one has finished or not", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r0", true, {{"1", "old"}});
	Run first(db, "r1");
	first.Claim();
	const auto plan = PlanFor(false);
	first.store.Stage(plan.columns);
	first.Read({{"1", "of the first"}, {"2", "of the first"}});
	Silence(db, 3 * HOUR);
	Run second(db, "r2");
	second.Claim();
	SECTION("still running") {
		CHECK(first.ApplyError(plan) == TAKEN_OVER);
		CHECK(db.Do(MIRROR) == "1|old");
		first.store.Release(first.record, TAKEN_OVER);
		CHECK(db.Do("SELECT run_id FROM lake._jira.sync_state") == "r2");
		second.store.Stage(plan.columns);
		second.Read({{"1", "of the second"}});
		CHECK(second.ApplyError(plan).empty());
	}
	SECTION("finished") {
		second.store.Stage(plan.columns);
		second.Read({{"1", "of the second"}});
		CHECK(second.ApplyError(plan).empty());
		CHECK(first.ApplyError(plan) == TAKEN_OVER);
		first.store.Release(first.record, TAKEN_OVER);
	}
	CHECK(db.Do(MIRROR) == "1|of the second");
	CHECK(db.Do(CLAIMS) == "0");
	CHECK(db.Do("SELECT run_id, committed FROM lake._jira.sync_runs ORDER BY run_id") == "r0|true\nr1|false\nr2|true");
}

TEST_CASE("a takeover at any step of the storing leaves the rows of one run", "[store][concurrent]") {
	size_t of_first = 0, of_second = 0;
	bool reached = true;
	for (int step = 1; reached; step++) {
		INFO("step " << step);
		Database db;
		db.Do("ATTACH ':memory:' AS lake");
		Load(db, "r0", true, {{"1", "old"}, {"2", "old"}});
		Run first(db, "r1"), second(db, "r2");
		first.Claim();
		const auto plan = PlanFor(false);
		first.store.Stage(plan.columns);
		first.Read({{"1", "first"}, {"3", "first"}});
		Silence(db, 3 * HOUR);
		reached = false;
		string refusal;
		first.At(step, [&] {
			reached = true;
			refusal = second.Refusal();
		});
		const auto error = first.ApplyError(plan);
		first.Undisturbed();
		if (!reached) {
			CHECK(error.empty());
			break;
		}
		if (error.empty()) {
			of_first++;
			CHECK(refusal == "jira_sync: another run claimed lake.main.issues at the same moment; try again when it "
			                 "ends");
			CHECK(db.Do(MIRROR) == "1|first\n2|old\n3|first");
		} else {
			of_second++;
			CHECK(error == TAKEN_OVER);
			CHECK(refusal.empty());
			CHECK(db.Do(MIRROR) == "1|old\n2|old");
			second.store.Stage(plan.columns);
			second.Read({{"2", "second"}, {"4", "second"}});
			CHECK(second.ApplyError(plan).empty());
			CHECK(db.Do(MIRROR) == "1|old\n2|second\n4|second");
		}
	}
	CHECK(of_first > 5);
	CHECK(of_second > 0);
}

TEST_CASE("a conflict with somebody else's change is tried again", "[store][concurrent]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r0", true, {{"1", "old"}, {"2", "old"}});
	Run run(db, "r1");
	run.Claim();
	const auto plan = PlanFor(false);
	run.store.Stage(plan.columns);
	run.Read({{"1", "new"}, {"3", "new"}});
	Connection other(db.db);
	SECTION("until it is through") {
		// deleted after the transaction of the run has begun: the first attempt still sees the row and would update it
		string failed = "not reached";
		run.At(6, [&] {
			const auto result = other.Query("DELETE FROM lake.main.issues WHERE id = '1'");
			failed = result->HasError() ? result->GetError() : "";
		});
		CHECK(run.ApplyError(plan).empty());
		CHECK(failed.empty());
		CHECK(run.record.counts.updated == 0);
		CHECK(run.record.counts.inserted == 2);
		CHECK(db.Do(MIRROR) == "1|new\n2|old\n3|new");
		CHECK(db.Do(COVERED) == "1|100|false\n2|100|false\n3|100|false");
		CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_runs") == "2");
	}
	SECTION("but not for ever") {
		REQUIRE_FALSE(other.Query("BEGIN")->HasError());
		REQUIRE_FALSE(other.Query("DELETE FROM lake.main.issues WHERE id = '1'")->HasError());
		CHECK_THAT(run.ApplyError(plan), ContainsSubstring("onflict"));
		other.Query("ROLLBACK");
		run.store.Release(run.record, "conflict");
		CHECK(db.Do(MIRROR) == "1|old\n2|old");
		CHECK(db.Do(CLAIMS) == "0");
	}
}

// --- what goes wrong leaves the old mirror

TEST_CASE("a failed run gives its claim back and is written down", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run run(db, "r1");
	run.Claim();
	run.record.mode = "full";
	run.store.Release(run.record, "it's broken");
	run.store.Release(run.record, "twice");
	CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_state") == "0");
	CHECK(db.Do("SELECT run_id, target, mode, committed, error, inserted, started <= finished FROM "
	            "lake._jira.sync_runs") == "r1|main.issues|full|false|it's broken|NULL|true");

	CHECK(Load(db, "r2", true, {{"1", "one"}}) == "inserted 1, updated 0, unchanged 0, left 0, deleted 0, restored 0");
	const auto state = "SELECT * EXCLUDE (running_since, alive_at, run_id) FROM lake._jira.sync_state";
	const auto before = db.Do(state);
	Run third(db, "r3");
	third.Claim();
	third.sql.Run("BEGIN"); // the reader broke off in the middle of something
	third.caller.Interrupt();
	third.store.Release(third.record, "stopped");
	CHECK(db.Do(state) == before);
	CHECK(db.Do(CLAIMS) == "0");
	CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_runs WHERE error = 'stopped'") == "1");
}

TEST_CASE("cancelled at any statement, the mirror is the old one or the new one", "[store][cancel]") {
	size_t failed = 0, through = 0;
	for (const bool is_first_run : {true, false}) {
		bool reached = true;
		for (int step = 1; reached; step++) {
			INFO((is_first_run ? "first run, step " : "step ") << step);
			Database db;
			db.Do("ATTACH ':memory:' AS lake");
			if (!is_first_run) {
				Load(db, "r0", true, {{"1", "old"}, {"2", "old"}});
			}
			Run run(db, "r1");
			reached = false;
			run.At(step, [&] {
				reached = true;
				run.caller.Interrupt();
			});
			const auto plan = PlanFor(is_first_run);
			const auto error = Run::ErrorIn([&] {
				run.Claim();
				run.store.Stage(plan.columns);
				run.Fill(READ_ROWS, "('1', 'SUP-1', now(), 'new'), ('3', 'SUP-3', now(), 'new')");
				run.Fill(READ_ISSUES, "('1', '100', now()), ('3', '100', now())");
				run.Fill(GONE_ISSUES, is_first_run ? "" : "('2', true)");
				run.store.Apply(plan, run.record);
			});
			run.Undisturbed();
			run.store.Release(run.record, error);
			if (error.empty()) {
				through += reached;
				CHECK(db.Do(MIRROR) == "1|new\n3|new");
			} else {
				failed++;
				CHECK_THAT(error, ContainsSubstring("Interrupted"));
				if (is_first_run) {
					CHECK(db.Do("SELECT count(*) FROM duckdb_tables() WHERE table_name = 'issues'") == "0");
				} else {
					CHECK(db.Do(MIRROR) == "1|old\n2|old");
					CHECK(db.Do(COVERED) == "1|100|false\n2|100|false");
					CHECK(db.Do(TABLES) == ALL_TABLES);
				}
			}
			if (db.Do("SELECT count(*) FROM duckdb_tables() WHERE table_name = 'sync_state'") == "1") {
				CHECK(db.Do(CLAIMS) == "0");
			}
			const bool starts_anew = is_first_run && !error.empty();
			Load(db, "r2", starts_anew, {{"9", "next"}});
			CHECK(db.Do("SELECT summary FROM lake.main.issues WHERE id = '9'") == "next");
		}
	}
	CHECK(failed > 20);
	CHECK(through >= 2); // at the COMMIT, which is not interrupted
}

#ifndef _WIN32
TEST_CASE("killed at any statement, the mirror is the old one or the new one", "[store][crash]") {
	size_t old = 0, renewed = 0;
	bool finished = false;
	for (int step = 1; !finished; step++) {
		INFO("step " << step);
		Folder folder;
		const auto attach = "ATTACH '" + folder.File("m.db") + "' AS lake";
		{
			Database db;
			db.Do(attach);
			Load(db, "r0", true, {{"1", "old"}, {"2", "old"}});
		}
		const auto child = fork();
		REQUIRE(child >= 0);
		if (child == 0) {
			alarm(60); // it must not wait for ever
			try {
				Database db;
				db.con.Query(attach);
				Run run(db, "r1");
				run.At(step, [] { _exit(9); });
				run.Claim();
				const auto plan = PlanFor(false);
				run.store.Stage(plan.columns);
				run.Fill(READ_ROWS, "('1', 'SUP-1', now(), 'new'), ('3', 'SUP-3', now(), 'new')");
				run.Fill(READ_ISSUES, "('1', '100', now()), ('3', '100', now())");
				run.Fill(GONE_ISSUES, "('2', true)");
				run.store.Apply(plan, run.record);
			} catch (...) {
				_exit(1);
			}
			_exit(0);
		}
		int status = 0;
		REQUIRE(waitpid(child, &status, 0) == child);
		REQUIRE(WIFEXITED(status));
		REQUIRE((WEXITSTATUS(status) == 9 || WEXITSTATUS(status) == 0));
		finished = WEXITSTATUS(status) == 0;

		Database db;
		db.Do(attach);
		const auto mirror = db.Do(MIRROR);
		CHECK(db.Do(TABLES) == ALL_TABLES);
		if (finished) {
			CHECK(mirror == "1|new\n3|new");
			renewed++;
			break;
		}
		CHECK(mirror == "1|old\n2|old");
		CHECK(db.Do(COVERED) == "1|100|false\n2|100|false");
		old++;
		if (db.Do(CLAIMS) == "1") {
			Run early(db, "r2");
			CHECK_THAT(early.Refusal(), ContainsSubstring("is in progress (run r1,"));
			Silence(db, 3 * HOUR);
		}
		CHECK(Load(db, "r2", false, {{"1", "new"}}, "('2', true)") ==
		      "inserted 0, updated 1, unchanged 0, left 0, deleted 1, restored 0");
		CHECK(db.Do(MIRROR) == "1|new");
	}
	CHECK(old > 15);
	CHECK(renewed == 1);
}
#endif

// --- what a run changes

TEST_CASE("a run removes exactly the issues it was told, and counts what it did", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r1", true, {{"1", "a"}, {"2", "b"}, {"3", "c"}, {"4", "d"}, {"5", "e"}, {"10", "ten"}});
	CHECK(Load(db, "r2", false, {{"1", "a"}, {"2", "B"}, {"6", "f"}}, "('3', true), ('4', false), ('77', true)",
	           "('5')") == "inserted 1, updated 1, unchanged 1, left 1, deleted 1, restored 0");
	CHECK(db.Do(MIRROR) == "1|a\n10|ten\n2|B\n5|e\n6|f");
	CHECK(db.Do(COVERED) == "1|100|false\n10|100|false\n2|100|false\n5|100|true\n6|100|false");
	CHECK(db.Do("SELECT target_rows, generation FROM lake._jira.sync_state") == "5|1");
	CHECK(db.Do("SELECT inserted, updated, unchanged, left_query, deleted FROM lake._jira.sync_runs WHERE run_id = "
	            "'r2'") == "1|1|1|1|1");
	// read again at last; and one that has never come
	CHECK(Load(db, "r3", false, {{"5", "e"}}, "", "('8')") ==
	      "inserted 0, updated 0, unchanged 1, left 0, deleted 0, restored 0");
	CHECK(db.Do(COVERED) == "1|100|false\n10|100|false\n2|100|false\n5|100|false\n6|100|false\n8|NULL|true");
	// a run with nothing to do
	CHECK(Load(db, "r4", false, {}) == "inserted 0, updated 0, unchanged 0, left 0, deleted 0, restored 0");
	CHECK(db.Do(MIRROR) == "1|a\n10|ten\n2|B\n5|e\n6|f");
}

TEST_CASE("a new row of an issue that did not change counts as restored", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r1", true, {{"1", "a"}});
	Run run(db, "r2");
	run.Claim();
	auto plan = PlanFor(false);
	plan.changed_since = DAY_OF_TESTS;
	run.store.Stage(plan.columns);
	run.Fill(READ_ROWS, "('2', 'SUP-2', '2027-01-01', 'back'), ('3', 'SUP-3', '2027-01-05 09:00:00+00', 'new'), "
	                    "('1', 'SUP-1', '2027-01-01', 'other')");
	run.Fill(READ_ISSUES,
	         "('2', '100', '2027-01-01'), ('3', '100', '2027-01-05 09:00:00+00'), ('1', '100', '2027-01-01')");
	const auto counts = run.store.Apply(plan, run.record);
	CHECK(counts.restored == 1);
	CHECK(counts.inserted == 1);
	CHECK(counts.updated == 1);
}

TEST_CASE("a full run replaces the mirror, but never a table that is not one", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r1", true, {{"1", "a"}, {"2", "b"}});
	db.Do("INSERT INTO lake._jira.sync_issues VALUES ('main.other', '1', '100', false)");
	CHECK(Load(db, "r2", true, {{"2", "B"}}) == "inserted 1, updated 0, unchanged 0, left 0, deleted 0, restored 0");
	CHECK(db.Do(MIRROR) == "2|B");
	CHECK(db.Do("SELECT target, issue_id FROM lake._jira.sync_issues ORDER BY ALL") == "main.issues|2\nmain.other|1");
	CHECK(db.Do("SELECT generation FROM lake._jira.sync_state") == "2");
	// the target was dropped
	db.Do("DROP TABLE lake.main.issues");
	CHECK(Load(db, "r3", true, {{"3", "c"}}) == "inserted 1, updated 0, unchanged 0, left 0, deleted 0, restored 0");
	CHECK(db.Do(MIRROR) == "3|c");

	Run run(db, "r4", In("lake", "main", "fresh"));
	run.Claim();
	const auto plan = PlanFor(true);
	run.store.Stage(plan.columns);
	run.Read({{"1", "a"}});
	db.Do("CREATE TABLE lake.main.fresh AS SELECT 'mine' AS id"); // while the run was reading
	CHECK_THAT(run.ApplyError(plan), ContainsSubstring("already exists"));
	run.store.Release(run.record, "exists");
	CHECK(db.Do("FROM lake.main.fresh") == "mine");
	CHECK_THAT(run.Refusal(), ContainsSubstring("lake.main.fresh exists and is not a mirror"));
}

TEST_CASE("a column that is gone keeps its values, a new one is added, one comes back", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	auto columns = OF_ISSUES;
	columns.push_back(Column("points", "DOUBLE"));
	{
		Run run(db, "r1");
		run.Claim();
		const auto plan = PlanFor(true, columns);
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('1', 'SUP-1', now(), 'a', 1.5), ('2', 'SUP-2', now(), 'b', 2.5)");
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now())");
		run.store.Apply(plan, run.record);
	}
	columns[4].gone = true;
	columns.push_back(Column("a \"new\" one", "VARCHAR[]"));
	{
		Run run(db, "r2");
		CHECK(run.Claim().binding.columns.size() == 5);
		auto plan = PlanFor(false, columns);
		plan.kind.refresh = true;
		plan.columns.added = {"a \"new\" one"};
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('1', 'SUP-1', now(), 'changed', ['x']), ('2', 'SUP-2', now(), 'b', NULL), "
		                    "('3', 'SUP-3', now(), 'c', ['z'])");
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now()), ('3', '100', now())");
		run.store.Apply(plan, run.record);
	}
	CHECK(db.Do("SELECT id, summary, points, \"a \"\"new\"\" one\" FROM lake.main.issues ORDER BY id") ==
	      "1|changed|1.5|[x]\n2|b|2.5|NULL\n3|c|NULL|[z]");
	columns[4].gone = false;
	{
		Run run(db, "r3");
		CHECK(run.Claim().binding.columns.at(4).gone);
		auto plan = PlanFor(false, columns);
		plan.kind.refresh = true;
		plan.columns.added = {"points"};
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('1', 'SUP-1', now(), 'changed', 7, ['x']), ('2', 'SUP-2', now(), 'b', 2.5, NULL), "
		                    "('3', 'SUP-3', now(), 'c', 3, ['z'])");
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now()), ('3', '100', now())");
		run.store.Apply(plan, run.record);
	}
	CHECK(db.Do("SELECT id, points FROM lake.main.issues ORDER BY id") == "1|7.0\n2|2.5\n3|3.0");

	// a run that does not read everything could not fill a column that somebody dropped
	db.Do("ALTER TABLE lake.main.issues DROP COLUMN points");
	Run run(db, "r4");
	run.Claim();
	const auto plan = PlanFor(false, columns);
	run.store.Stage(plan.columns);
	CHECK(run.ApplyError(plan) ==
	      "jira_sync: lake.main.issues has no column 'points' any more; full := true loads it anew");
}

TEST_CASE("rows that were doubled by hand are one again", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r1", true, {{"1", "a"}, {"2", "b"}});
	db.Do("INSERT INTO lake.main.issues FROM lake.main.issues WHERE id = '1'");
	Run run(db, "r2");
	const auto stored = run.Claim();
	CHECK(stored.rows_now == 3);
	CHECK(stored.state.rows == 2);
	run.store.Release(run.record, "");
	CHECK(Load(db, "r3", false, {{"1", "a"}, {"2", "b"}}) ==
	      "inserted 0, updated 1, unchanged 1, left 0, deleted 0, restored 0");
	CHECK(db.Do(MIRROR) == "1|a\n2|b");
}

TEST_CASE("an issue that two pages brought is there once, the newest of it", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Run run(db, "r1");
	run.Claim();
	const auto plan = PlanFor(true);
	run.store.Stage(plan.columns);
	run.Fill(READ_ROWS, "('1', 'SUP-1', '2027-01-02', 'new'), ('1', 'SUP-1', '2027-01-01', 'old')");
	run.Fill(READ_ISSUES, "('1', '100', '2027-01-02'), ('1', '100', '2027-01-01')");
	CHECK(run.store.Apply(plan, run.record).inserted == 1);
	CHECK(db.Do(MIRROR) == "1|new");
	CHECK(db.Do(COVERED) == "1|100|false");
}

TEST_CASE("what was read does not fit together: nothing is stored", "[store]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	Load(db, "r1", true, {{"1", "a"}, {"2", "b"}});
	Run run(db, "r2");
	run.Claim();
	const auto plan = PlanFor(false);
	run.store.Stage(plan.columns);
	const string row = "('1', 'SUP-1', now(), 'x')", issue = "('1', '100', now())";
	SECTION("a row of an issue that is not among those read") {
		run.Fill(READ_ROWS, row);
	}
	SECTION("an issue without a row") {
		run.Fill(READ_ISSUES, issue);
	}
	SECTION("a row without an id") {
		run.Fill(READ_ROWS, "(NULL, 'SUP-1', now(), 'x')");
		run.Fill(READ_ISSUES, "(NULL, '100', now())");
	}
	SECTION("read and gone") {
		run.Fill(READ_ROWS, row);
		run.Fill(READ_ISSUES, issue);
		run.Fill(GONE_ISSUES, "('1', true)");
	}
	SECTION("gone and to be read again") {
		run.Fill(GONE_ISSUES, "('1', true)");
		run.Fill(READ_AGAIN, "('1')");
	}
	SECTION("gone in two ways") {
		run.Fill(GONE_ISSUES, "('1', true), ('1', false)");
	}
	SECTION("gone without an id") {
		run.Fill(GONE_ISSUES, "(NULL, true)");
	}
	CHECK_THAT(run.ApplyError(plan), StartsWith("jira_sync: a mistake in the extension, please report it: "));
	CHECK(db.Do(MIRROR) == "1|a\n2|b");
	run.store.Release(run.record, "x");
	CHECK(db.Do(CLAIMS) == "0");
}

TEST_CASE("comments: all rows of an issue are replaced, others stay", "[store][children]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	const std::vector<SyncColumn> columns = {Column("id"), Column("issue_id"), Column("body")};
	const auto target = In("lake", "main", "comments");
	const auto rows = "SELECT issue_id, id, body FROM lake.main.comments ORDER BY ALL";
	{
		Run run(db, "r1", target);
		run.Claim();
		const auto plan = PlanFor(true, columns, SyncTable::COMMENTS);
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('c1', '1', 'a'), ('c2', '1', 'b'), ('c3', '1', 'c'), ('c4', '2', 'd'), ('c5', '3', 'e'), "
		                    "('c6', '3', 'f'), ('c7', '4', 'g')");
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now()), ('3', '100', now()), ('4', '100', now()), "
		                      "('5', '100', now())"); // the last one has no comment
		CHECK(run.store.Apply(plan, run.record).inserted == 7);
	}
	CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_issues WHERE target = 'main.comments'") == "5");
	{
		Run run(db, "r2", target);
		CHECK(run.Claim().binding.table == SyncTable::COMMENTS);
		const auto plan = PlanFor(false, columns, SyncTable::COMMENTS);
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('c1', '1', 'a'), ('c2', '1', 'B'), ('c8', '1', 'h')"); // c3 is not there any more
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now())");           // 2 has none any more
		run.Fill(GONE_ISSUES, "('3', true), ('5', true)");
		run.Fill(READ_AGAIN, "('4')");
		const auto counts = run.store.Apply(plan, run.record);
		CHECK(counts.inserted == 1);
		CHECK(counts.updated == 1);
		CHECK(counts.unchanged == 1);
		CHECK(counts.deleted == 4); // c3, c4, c5, c6
		CHECK(counts.left_query == 0);
	}
	CHECK(db.Do(rows) == "1|c1|a\n1|c2|B\n1|c8|h\n4|c7|g");
	CHECK(db.Do(COVERED) == "1|100|false\n2|100|false\n4|100|true");
	CHECK(db.Do("SELECT target_rows FROM lake._jira.sync_state") == "4");
}

TEST_CASE("links: the same id under both ends", "[store][children]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	const std::vector<SyncColumn> columns = {Column("id"), Column("issue_id"), Column("linked_issue_id"),
	                                         Column("type")};
	const auto target = In("lake", "main", "links");
	{
		Run run(db, "r1", target);
		run.Claim();
		const auto plan = PlanFor(true, columns, SyncTable::LINKS);
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS, "('7', '1', '2', 'blocks'), ('7', '2', '1', 'is blocked by'), ('8', '1', '3', 'blocks'), "
		                    "('8', '3', '1', 'is blocked by')");
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now()), ('3', '100', now())");
		CHECK(run.store.Apply(plan, run.record).inserted == 4);
	}
	Run run(db, "r2", target);
	run.Claim();
	const auto plan = PlanFor(false, columns, SyncTable::LINKS);
	run.store.Stage(plan.columns);
	run.Fill(READ_ROWS, "('8', '1', '3', 'clones')");
	run.Fill(READ_ISSUES, "('1', '100', now())");
	run.Fill(GONE_ISSUES, "('2', false)");
	const auto counts = run.store.Apply(plan, run.record);
	CHECK(counts.updated == 1);
	CHECK(counts.deleted == 1);
	CHECK(counts.left_query == 1);
	CHECK(db.Do("SELECT issue_id, id, type FROM lake.main.links ORDER BY ALL") == "1|8|clones\n3|8|is blocked by");
}

TEST_CASE("the history grows, and a change is replaced as a whole", "[store][children]") {
	Database db;
	db.Do("ATTACH ':memory:' AS lake");
	const std::vector<SyncColumn> columns = {Column("id"), Column("issue_id"), Column("field"), Column("to_text")};
	const auto target = In("lake", "main", "changelog");
	const auto rows = "SELECT issue_id, id, field, to_text FROM lake.main.changelog ORDER BY ALL";
	{
		Run run(db, "r1", target);
		run.Claim();
		const auto plan = PlanFor(true, columns, SyncTable::CHANGELOG);
		run.store.Stage(plan.columns);
		run.Fill(READ_ROWS,
		         "('h1', '1', 'status', 'Done'), ('h1', '1', 'points', NULL), ('h2', '1', 'status', 'Open'), "
		         "('h3', '1', 'labels', 'x'), ('h3', '1', 'labels', 'x'), ('h9', '2', 'status', 'Done')");
		run.Fill(READ_ISSUES, "('1', '100', now()), ('2', '100', now())");
		CHECK(run.store.Apply(plan, run.record).inserted == 6);
	}
	Run run(db, "r2", target);
	run.Claim();
	const auto plan = PlanFor(false, columns, SyncTable::CHANGELOG);
	run.store.Stage(plan.columns);
	// h2 did not come and stays; h1 has another text and a field less; h3 is the same, with two rows alike
	run.Fill(READ_ROWS, "('h1', '1', 'status', 'Closed'), ('h3', '1', 'labels', 'x'), ('h3', '1', 'labels', 'x'), "
	                    "('h4', '1', 'a', 'b'), ('h4', '1', 'c', 'd')");
	run.Fill(READ_ISSUES, "('1', '100', now())");
	run.Fill(GONE_ISSUES, "('2', true)");
	const auto counts = run.store.Apply(plan, run.record);
	CHECK(db.Do(rows) == "1|h1|status|Closed\n1|h2|status|Open\n1|h3|labels|x\n1|h3|labels|x\n1|h4|a|b\n1|h4|c|d");
	CHECK(counts.inserted == 2);
	CHECK(counts.updated == 1);
	CHECK(counts.unchanged == 2);
	CHECK(counts.deleted == 1);
}

TEST_CASE("names with quotes, dots and letters of any alphabet", "[store][quoting]") {
	Folder folder;
	Database db;
	const string alias = "my \"lake\".x", schema = "a.b 'c'", table = "t\xC3\xA4.\"\xE6\x97\xA5\xE6\x9C\xAC\"; --";
	db.Do("ATTACH '" + folder.File("m.db") + "' AS " + jira::Quote(alias));
	db.Do("CREATE SCHEMA " + jira::Quote(alias) + "." + jira::Quote(schema));
	std::vector<SyncColumn> columns = OF_ISSUES;
	for (auto name : {"a.b", "say \"yes\"", "it's", "\xC3\x84rger", "rowid", "found", "k0", "count", "select"}) {
		columns.push_back(Column(name));
	}
	const auto target = In(alias, schema, table);
	const auto load = [&](const string &run_id, bool full, const string &id, const string &value) {
		Run run(db, run_id, target);
		const auto stored = run.Claim();
		CHECK(stored.exists == !full);
		const auto plan = PlanFor(full, columns);
		run.store.Stage(plan.columns);
		string values;
		for (int i = 0; i < 10; i++) {
			values += ", " + jira::Literal(value);
		}
		run.Fill(READ_ROWS, "(" + jira::Literal(id) + ", 'K', now()" + values + ")");
		run.Fill(READ_ISSUES, "(" + jira::Literal(id) + ", '100', now())");
		run.store.Apply(plan, run.record);
	};
	load("r1", true, "1", "a");
	load("r2", false, "1", "it's \"b\"");
	load("r'3", false, "2", "c");
	const auto name = jira::Quote(alias) + "." + jira::Quote(schema) + "." + jira::Quote(table);
	CHECK(db.Do("SELECT id, \"say \"\"yes\"\"\", \"it's\", \"rowid\", \"k0\", \"select\" FROM " + name +
	            " ORDER BY id") == "1|it's \"b\"|it's \"b\"|it's \"b\"|it's \"b\"|it's \"b\"\n2|c|c|c|c|c");
	CHECK(db.Do("SELECT target FROM " + jira::Quote(alias) + "._jira.sync_state") == schema + "." + table);
}

TEST_CASE("the target may lie in the database that the caller works in", "[store]") {
	Folder folder;
	const auto file = folder.File("here.db");
	Database db;
	db.Do("ATTACH '" + file + "' AS here");
	db.Do("USE here");
	db.Do("CREATE TABLE _jira_rows AS SELECT 'mine' AS id"); // a name that the store uses, as a temporary one
	Load(db, "r1", true, {{"1", "a"}}, "", "", In("here"));
	CHECK(Load(db, "r2", false, {{"1", "b"}}, "", "", In("here")) ==
	      "inserted 0, updated 1, unchanged 0, left 0, deleted 0, restored 0");
	CHECK(db.Do("SELECT summary FROM here.main.issues") == "b");
	CHECK(db.Do("FROM here.main._jira_rows") == "mine");
	CHECK(db.Do("SELECT count(*) FROM duckdb_tables() WHERE database_name = 'temp'") == "0");
}

// --- hidden: they need extensions, or minutes

namespace {

//! DuckDB 2.0 loads extensions only in a program that asks for it, before the database is opened.
struct Loading {
	Loading() {
#if DATAZOO_HTTP_DUCKDB_2
		static const auto failed = duckdb_register_static_extension(duckdb_extension_loadable_extensions_describe);
		REQUIRE(failed == 0);
#endif
	}
};

struct Lake {
	Loading loading;
	Folder folder;
	Database db;

	Lake() {
		const auto extensions = std::getenv("JIRA_TEST_EXTENSIONS");
		REQUIRE(extensions);
		// a build without a tag has a hash for a version, and takes nothing of the release otherwise
		db.Do("SET GLOBAL allow_extensions_metadata_mismatch = true");
		db.Do("LOAD '" + string(extensions) + "/parquet.duckdb_extension'");
		db.Do("LOAD '" + string(extensions) + "/ducklake.duckdb_extension'");
		db.Do("ATTACH 'ducklake:" + folder.File("meta.db") + "' AS lake (DATA_PATH '" + folder.File("data") + "/')");
	}
};

} // namespace

TEST_CASE("DuckLake: runs, a takeover, and two snapshots for a run", "[.][ducklake]") {
	Lake lake;
	auto &db = lake.db;
	CHECK(Load(db, "r1", true, {{"1", "a"}, {"2", "b"}, {"3", "c"}}) ==
	      "inserted 3, updated 0, unchanged 0, left 0, deleted 0, restored 0");
	const auto snapshots = "SELECT count(*) FROM lake.snapshots()";
	const auto before = std::stoi(db.Do(snapshots));
	CHECK(Load(db, "r2", false, {{"1", "a"}, {"2", "B"}, {"4", "d"}}, "('3', true)") ==
	      "inserted 1, updated 1, unchanged 1, left 0, deleted 1, restored 0");
	CHECK(std::stoi(db.Do(snapshots)) == before + 2);
	CHECK(db.Do(MIRROR) == "1|a\n2|B\n4|d");
	CHECK(db.Do(CLAIMS) == "0");

	Run first(db, "r3");
	first.Claim();
	const auto plan = PlanFor(false);
	first.store.Stage(plan.columns);
	first.Read({{"1", "first"}});
	Silence(db, 3 * HOUR);
	Load(db, "r4", false, {{"1", "second"}});
	CHECK(first.ApplyError(plan) == TAKEN_OVER);
	first.store.Release(first.record, TAKEN_OVER);
	CHECK(db.Do("SELECT summary FROM lake.main.issues WHERE id = '1'") == "second");
	CHECK(Load(db, "r5", true, {{"9", "z"}}) == "inserted 1, updated 0, unchanged 0, left 0, deleted 0, restored 0");
	CHECK(db.Do(MIRROR) == "9|z");

	Run refused(db, "r6", In("lake", "main", "missing"));
	const auto now = db.Do(snapshots);
	CHECK_THROWS(refused.store.Claim("r6", [](const StoredMirror &) { throw std::invalid_argument("no"); }));
	CHECK(db.Do(snapshots) == now);
}

TEST_CASE("DuckLake: of first runs that claim the same target at once one gets it", "[.][ducklake]") {
	for (int round = 0; round < 10; round++) {
		Lake lake;
		auto &db = lake.db;
		if (round % 2 == 1) { // the state tables are there, the row of this target is not
			Load(db, "r0", true, {{"0", "zero"}}, "", "", In("lake", "main", "other"));
		}
		std::vector<std::unique_ptr<Run>> runs;
		for (int i = 0; i < 3; i++) {
			runs.emplace_back(new Run(db, "r" + std::to_string(i + 1)));
		}
		std::vector<string> refusals(runs.size());
		std::vector<std::thread> threads;
		for (size_t i = 0; i < runs.size(); i++) {
			threads.emplace_back([&, i] { refusals[i] = runs[i]->Refusal(); });
		}
		for (auto &thread : threads) {
			thread.join();
		}
		size_t winners = 0;
		for (auto &refusal : refusals) {
			INFO(refusal);
			winners += refusal.empty();
			CHECK((refusal.empty() || refusal.find("is in progress") != string::npos ||
			       refusal.find("at the same moment") != string::npos));
		}
		CHECK(winners == 1);
		CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_state WHERE target = 'main.issues'") == "1");
	}
}

TEST_CASE("DuckLake: mirrors that commit at the same time are all stored", "[.][ducklake]") {
	for (int round = 0; round < 5; round++) {
		Lake lake;
		auto &db = lake.db;
		for (int step = 0; step < 2; step++) {
			std::vector<std::thread> threads;
			std::vector<string> errors(3);
			for (size_t i = 0; i < errors.size(); i++) {
				threads.emplace_back([&, i] {
					errors[i] = Run::ErrorIn([&] {
						const auto name = std::to_string(i);
						Load(db, "r" + name + "_" + std::to_string(step), step == 0, {{name, std::to_string(step)}}, "",
						     "", In("lake", "main", "t" + name));
					});
				});
			}
			for (auto &thread : threads) {
				thread.join();
			}
			for (auto &error : errors) {
				CHECK(error == "");
			}
		}
		CHECK(db.Do("SELECT count(*) FROM lake._jira.sync_state WHERE run_id IS NULL") == "3");
		CHECK(db.Do("SELECT summary FROM lake.main.t2") == "1");
	}
}

#ifdef __linux__
TEST_CASE("a million issues do not need more memory than DuckDB may use", "[.][memory]") {
	Folder folder;
	Database db;
	db.Do("SET memory_limit = '1GB'");
	db.Do("SET threads = 4");
	db.Do("SET temp_directory = '" + folder.File("tmp") + "'");
	db.Do("ATTACH '" + folder.File("m.db") + "' AS lake");
	const auto megabytes = [](const string &what) { // VmRSS or VmHWM
		std::ifstream status("/proc/self/status");
		for (string line; std::getline(status, line);) {
			if (line.compare(0, what.size(), what) == 0) {
				return std::stol(line.substr(what.size() + 1)) / 1024;
			}
		}
		return 0L;
	};
	const auto run_with = [&](const string &run_id, bool full, const string &text) {
		std::ofstream("/proc/self/clear_refs") << 5; // the peak begins anew
		const auto start = std::chrono::steady_clock::now();
		Run run(db, run_id);
		run.Claim();
		const auto plan = PlanFor(full);
		run.store.Stage(plan.columns);
		run.sql.Run("INSERT INTO " + string(READ_ROWS) + " SELECT i::VARCHAR, 'SUP-' || i, '2027-01-05 08:00:00+00', " +
		            text + " FROM range(1000000) t(i)");
		run.sql.Run("INSERT INTO " + string(READ_ISSUES) + " SELECT i::VARCHAR, '100', now() FROM range(1000000) t(i)");
		const auto staged = std::chrono::steady_clock::now();
		const auto counts = run.store.Apply(plan, run.record);
		const auto end = std::chrono::steady_clock::now();
		const auto seconds = [](std::chrono::steady_clock::duration span) {
			return std::to_string(std::chrono::duration<double>(span).count());
		};
		WARN(run_id << ": staged in " << seconds(staged - start) << " s, stored in " << seconds(end - staged)
		            << " s, peak " << megabytes("VmHWM:") << " MB; inserted " << counts.inserted << ", updated "
		            << counts.updated << ", unchanged " << counts.unchanged);
		CHECK(megabytes("VmHWM:") < 2048);
		return counts;
	};
	// about 1 KB of text that does not compress to nothing
	const auto text = [](const string &seed) {
		return "array_to_string(list_transform(range(32), lambda j: md5((" + seed + " + i * 40 + j)::VARCHAR)), '')";
	};
	CHECK(run_with("full", true, text("0")).inserted == 1000000);
	CHECK(run_with("nothing changed", false, text("0")).unchanged == 1000000);
	CHECK(run_with("everything changed", false, text("7")).updated == 1000000);
	CHECK(db.Do("SELECT count(*), count(DISTINCT id) FROM lake.main.issues") == "1000000|1000000");
}
#endif
