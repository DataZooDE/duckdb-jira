// The internal connection of jira_sync (jira_internal.hpp): the caller's settings, cancelling, quoting. Against the
// mock: test/duckdb/run.sh. internal(sql) is a table function that runs sql on an Internal of the query that calls it,
// as jira_sync does, and returns the first value.
#include "jira_internal.hpp"
#include "jira_register.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdlib>
#include <thread>

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;

namespace {

//! Runs for hours, and looks at the interrupt once for every chunk.
constexpr const char *ENDLESS = "SELECT count(*) FROM range(1000000000000) t(i) WHERE hash(i) % 2 = 0";

struct RunBind : public TableFunctionData {
	string sql;
};
struct RunState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	auto bind = make_uniq<RunBind>();
	bind->sql = StringValue::Get(input.inputs[0]);
	types = {LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"value"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RunState>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RunState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	Internal internal(context);
	const auto value = internal.One(input.bind_data->Cast<RunBind>().sql);
	output.data[0].SetValue(0, value.IsNull() ? Value(LogicalType::VARCHAR) : Value(value.ToString()));
	duckdb_compat::SetChildCardinality(output, 1);
}

struct Caller {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	Caller() : db(nullptr, Config()), con(db) {
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core); // chr and current_setting, which every DuckDB has
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterCatalog(loader);
		RegisterPing(loader);
		RegisterConversionFailures(loader);
		TableFunction run("internal", {LogicalType::VARCHAR}, Scan, Bind, Init);
		loader.RegisterFunction(run);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SELECT jira_mock('POST', '/__mock/reset')");
	}
	//! The first value, "" if there is none.
	string Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		for (auto &row : *result) {
			return row.IsNull(0) ? "" : row.template GetValue<string>(0);
		}
		return "";
	}
	//! The error of the statement, "" if it succeeded.
	string ErrorOf(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetError() : "";
	}
	void Attach() {
		const auto url = std::getenv("JIRA_MOCK_URL");
		Do("CREATE SECRET j (TYPE jira, SITE '" + string(url ? url : "") +
		   "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		Do("ATTACH '' AS j (TYPE jira, SECRET j)");
	}
	string Requests() {
		return Do("SELECT jira_mock('GET', '/__mock/requests')");
	}
	void Forget() {
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
};

string Text(Internal &sql, const string &query) {
	const auto value = sql.One(query);
	return value.IsNull() ? "NULL" : value.ToString();
}

double SecondsSince(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

//! Interrupts the caller while it is at work.
struct CtrlC {
	std::thread thread;
	explicit CtrlC(Connection &con)
	    : thread([&con] {
		      std::this_thread::sleep_for(std::chrono::milliseconds(500));
		      con.Interrupt();
	      }) {
	}
	~CtrlC() {
		thread.join();
	}
};

} // namespace

TEST_CASE("the internal connection has jira_pushdown on, though the caller switched it off", "[internal]") {
	Caller caller;
	caller.Attach();
	const auto id = caller.Do("SELECT id FROM j.issues ORDER BY id::BIGINT LIMIT 1");
	const auto by_id = "SELECT id FROM j.issues WHERE id = '" + id + "'";
	caller.Do("SET GLOBAL jira_pushdown = false");
	caller.Do("SET jira_pushdown = false");

	caller.Forget();
	CHECK(caller.Do(by_id) == id);
	CHECK_THAT(caller.Requests(), ContainsSubstring("/search/jql")); // without the pushdown it is a search

	Internal sql(*caller.con.context);
	CHECK(Text(sql, "SELECT current_setting('jira_pushdown')") == "true");
	caller.Forget();
	CHECK(Text(sql, by_id) == id);
	CHECK_THAT(caller.Requests(), !ContainsSubstring("/search/jql"));
	CHECK(caller.Do("SELECT current_setting('jira_pushdown')") == "false");
}

TEST_CASE("the caller's settings that a scan reads are taken over, also one that was reset", "[internal]") {
	Caller caller;
	const std::vector<std::pair<string, string>> settings = {{"jira_allow_insecure_loopback", "false"},
	                                                         {"jira_ca_cert_file", "'/tmp/it''s ca.pem'"},
	                                                         {"jira_max_retries", "9"},
	                                                         {"jira_max_retry_wait", "7"},
	                                                         {"jira_max_streams", "3"},
	                                                         {"jira_metadata_ttl", "0"}};
	for (auto &setting : settings) {
		caller.Do("SET " + setting.first + " = " + setting.second);
	}
	// the database says something else than the caller, who went back to the default
	caller.Do("SET GLOBAL jira_max_retries = 1");
	caller.Do("RESET SESSION jira_max_retries");
	Internal sql(*caller.con.context);
	for (auto &setting : settings) {
		const auto of_caller = caller.Do("SELECT current_setting('" + setting.first + "')");
		INFO(setting.first);
		CHECK(Text(sql, "SELECT current_setting('" + setting.first + "')") == of_caller);
	}
	CHECK(Text(sql, "SELECT current_setting('jira_max_streams')") == "3");
}

TEST_CASE("an identifier and a literal keep every character", "[internal][quoting]") {
	Caller caller;
	Internal sql(*caller.con.context);
	const std::vector<string> texts = {"plain",
	                                   "",
	                                   "it's",
	                                   "'; DROP TABLE x; --",
	                                   "say \"yes\"",
	                                   "a.b.c",
	                                   "back\\slash",
	                                   "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x90\x9E",
	                                   string("a\0b", 3),
	                                   string("\0'\0", 3),
	                                   string("\0", 1)};
	for (auto &text : texts) {
		INFO(text.size() << " bytes: " << text);
		const auto value = sql.One("SELECT " + jira::Literal(text));
		REQUIRE_FALSE(value.IsNull());
		CHECK(StringValue::Get(value) == text);
		// also where a literal is compared
		CHECK(Text(sql, "SELECT count(*) FROM (SELECT " + jira::Literal(text) + " AS x) WHERE x IN (" +
		                    jira::Literal(text) + ")") == "1");
	}
	CHECK_THROWS_WITH(jira::Quote(string("a\0b", 3)), ContainsSubstring("an identifier cannot hold a zero byte"));

	const string schema = "a.b \"c\" 'd'", table = "t.\"x\"; --", column = "\xC3\xA4 \"'.";
	sql.Run("CREATE SCHEMA " + jira::Quote(schema));
	const auto name = jira::Quote("memory") + "." + jira::Quote(schema) + "." + jira::Quote(table);
	sql.Run("CREATE TABLE " + name + " (" + jira::Quote(column) + " VARCHAR, n BIGINT)");
	CHECK(sql.TableExists("memory", schema, table));
	const auto columns = sql.TableColumns("memory", schema, table);
	REQUIRE(columns.size() == 2);
	CHECK(columns[0].first == column);
	CHECK(columns[0].second == "VARCHAR");
	CHECK(columns[1].first == "n");
	CHECK(columns[1].second == "BIGINT");
}

TEST_CASE("a table is looked for in its database only", "[internal]") {
	Caller caller;
	caller.Attach();
	caller.Do("CREATE TABLE memory.main.there (i INTEGER)");
	caller.Do("CREATE VIEW memory.main.seen AS SELECT 1");
	Internal sql(*caller.con.context);
	caller.Forget();
	CHECK(sql.TableExists("memory", "main", "there"));
	CHECK_FALSE(sql.TableExists("memory", "main", "seen"));
	CHECK_FALSE(sql.TableExists("memory", "main", "issues"));
	CHECK_FALSE(sql.TableExists("memory", "nowhere", "there"));
	CHECK_FALSE(sql.TableExists("nowhere", "main", "there"));
	CHECK(sql.TableColumns("memory", "main", "issues").empty());
	CHECK_THAT(caller.Requests(), !ContainsSubstring("/rest/"));
}

TEST_CASE("an error of the inner query arrives with its message", "[internal]") {
	Caller caller;
	Internal sql(*caller.con.context);
	CHECK_THROWS_WITH(sql.Run("SELECT * FROM nowhere"), ContainsSubstring("Table with name nowhere does not exist"));
	CHECK_THROWS_WITH(sql.RunToTheEnd("SELECT error('the reason')"), ContainsSubstring("the reason"));
	CHECK_THAT(caller.ErrorOf("FROM internal('SELECT error(''seen by the caller'')')"),
	           ContainsSubstring("seen by the caller"));
	CHECK(Text(sql, "SELECT 1") == "1");
	CHECK(sql.One("SELECT 1 WHERE false").IsNull());
}

TEST_CASE("with one thread the inner query runs inside the caller's", "[internal]") {
	Caller caller;
	caller.Do("SET threads = 1");
	CHECK(caller.Do("FROM internal('SELECT sum(i) FROM range(1000000) t(i)')") == "499999500000");
	caller.Attach();
	CHECK_FALSE(caller.Do("FROM internal('SELECT count(*) FROM (SELECT id, summary FROM j.issues)')").empty());
}

TEST_CASE("the caller's interrupt ends a running inner query, and cleanup still runs", "[internal][cancel]") {
	Caller caller;
	const auto start = std::chrono::steady_clock::now();
	{
		CtrlC ctrl_c(caller.con);
		CHECK_THAT(caller.ErrorOf("FROM internal('" + string(ENDLESS) + "')"), ContainsSubstring("Interrupted"));
	}
	CHECK(SecondsSince(start) < 30);
	CHECK(caller.Do("SELECT 1") == "1");

	Internal sql(*caller.con.context);
	sql.Run("CREATE TEMPORARY TABLE scratch (i INTEGER)");
	sql.Run("BEGIN");
	sql.Run("INSERT INTO scratch VALUES (1)");
	// the flag stays, as no query of the caller is running that would take it
	caller.con.Interrupt();
	CHECK_THROWS_WITH(sql.Run("SELECT 1"), ContainsSubstring("Interrupted"));
	sql.RunToTheEnd("ROLLBACK");
	CHECK(sql.RunToTheEnd("SELECT count(*) FROM scratch").at(0).at(0).ToString() == "0");
	sql.RunToTheEnd("DROP TABLE scratch");
}

TEST_CASE("an interrupted caller does not stop a COMMIT or what cleans up", "[internal][cancel]") {
	Caller caller;
	Internal sql(*caller.con.context);
	sql.Run("CREATE TABLE memory.main.kept (i BIGINT)");
	sql.Run("BEGIN");
	sql.Run("INSERT INTO memory.main.kept VALUES (1)");
	caller.con.Interrupt();
	sql.RunToTheEnd("COMMIT");
	CHECK(sql.RunToTheEnd("SELECT count(*) FROM memory.main.kept").at(0).at(0).ToString() == "1");
	// long enough for a watcher to look more than once
	const auto rows = sql.RunToTheEnd("SELECT count(*) FROM range(300000000) t(i) WHERE hash(i) % 2 = 0");
	CHECK(rows.size() == 1);
}

#if DATAZOO_HTTP_DUCKDB_2
TEST_CASE("max_execution_time of the caller ends a running inner query", "[internal][cancel]") {
	Caller caller;
	caller.Do("SET max_execution_time = 1000");
	const auto start = std::chrono::steady_clock::now();
	CHECK_THAT(caller.ErrorOf("FROM internal('" + string(ENDLESS) + "')"),
	           ContainsSubstring("Query exceeded maximum execution time"));
	CHECK(SecondsSince(start) < 30);
}

TEST_CASE("the database's max_execution_time does not stop a COMMIT or what cleans up", "[internal][cancel]") {
	Caller caller;
	Internal sql(*caller.con.context);
	caller.Do("SET GLOBAL max_execution_time = 100");
	const auto rows = sql.RunToTheEnd("SELECT count(*) FROM range(1000000000) t(i) WHERE hash(i) % 2 = 0");
	CHECK(rows.size() == 1);
}
#endif
