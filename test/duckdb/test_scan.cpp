// The scans of the tables issues and links without a catalog: scan_issues(secret) stands for `FROM j.issues`,
// scan_links(secret) for `FROM j.links`. Every fault of the mock at every request: an error or all rows, never fewer.
// Against the mock: test/duckdb/run.sh.
#include "between.hpp"

#include "jira_error_json.hpp"
#include "jira_issue_scan.hpp"
#include "jira_register.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <thread>

namespace duckdb {
namespace jira {
extern std::atomic<int64_t> names_seconds_ahead; // jira_names.cpp
} // namespace jira
} // namespace duckdb

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;

namespace {

constexpr const char *SEARCH = "/rest/api/3/search/jql";
constexpr const char *FETCH = "/rest/api/3/issue/bulkfetch";
constexpr const char *MYSELF = "/rest/api/3/myself";
constexpr const char *FIELDS = "/rest/api/3/field";
constexpr const char *REJECTED =
    "The site rejected the login of secret 'j'. Check its EMAIL and API_TOKEN; a token can "
    "be expired or revoked";

auto Is(const string &text) {
	return Catch::Matchers::Equals(text);
}

string Env(const char *name) {
	const auto value = std::getenv(name);
	return value ? value : "";
}

//! What the catalog will do: the columns of /field, id and key first.
shared_ptr<const Metadata> ReadColumns(ClientContext &context, Site &site, RichText rich_text) {
	std::vector<FieldMeta> fields;
	string error;
	if (!ParseFields(site.Send(context, site.Api().Fields()).body, fields, error)) {
		throw IOException(error);
	}
	auto metadata = make_shared_ptr<Metadata>();
	metadata->columns = {{"id", "issuekey", "", FieldKind::TEXT}, {"key", "issuekey", "", FieldKind::TEXT}};
	for (auto &column : BuildColumns(fields)) {
		metadata->columns.push_back(column);
	}
	for (auto &column : metadata->columns) {
		metadata->types.push_back(TypeOf(column.kind, rich_text));
	}
	return metadata;
}

unique_ptr<FunctionData> BindTest(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                  duckdb_compat::BindNames &names) {
	auto bind = make_uniq<IssueScanBind>();
	auto &attached = bind->attached;
	attached.name = "j";
	attached.site = SiteOf(context, StringValue::Get(input.inputs[0]));
	const auto projects = duckdb_compat::FindNamedParameter(input.named_parameters, "projects");
	if (projects) { // '10000 DEV,10001 SUP'
		for (auto &project : StringUtil::Split(StringValue::Get(*projects), ',')) {
			const auto parts = StringUtil::Split(project, ' ');
			attached.options.projects.ids.push_back(parts[0]);
			attached.options.projects.keys.push_back(parts[1]);
		}
	}
	const auto jql = duckdb_compat::FindNamedParameter(input.named_parameters, "jql");
	if (jql) {
		bind->jql = SplitJql(StringValue::Get(*jql));
	}
	bind->metadata = ReadColumns(context, *attached.site, attached.options.rich_text);
	types = bind->metadata->types;
	for (auto &column : bind->metadata->columns) {
		names.emplace_back(column.name);
	}
	return std::move(bind);
}

vector<TableSpec> LinkTables() {
	vector<TableSpec> tables;
	AddLinkTable(tables);
	return tables;
}

unique_ptr<FunctionData> BindLinks(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                   duckdb_compat::BindNames &names) {
	Attached attached;
	attached.name = "j";
	attached.site = SiteOf(context, StringValue::Get(input.inputs[0]));
	const auto table = LinkTables().at(0);
	types = table.types;
	for (auto &column : table.columns) {
		names.emplace_back(column);
	}
	return table.bind(context, attached);
}

//! One row of each scan as one text, which no two rows share.
constexpr const char *ISSUE_ROWS = "SELECT id FROM scan_issues('j')";
constexpr const char *LINK_ROWS = "SELECT issue_id || ' ' || id || ' ' || direction FROM scan_links('j')";

virtual_column_map_t VirtualColumns(ClientContext &, optional_ptr<FunctionData> bind_data) {
	virtual_column_map_t out;
	out.insert({COLUMN_IDENTIFIER_ROW_ID, TableColumn(duckdb_compat::FunctionName("rowid"), LogicalType::VARCHAR)});
	auto &metadata = *bind_data->Cast<IssueScanBind>().metadata;
	for (idx_t i = 0; i < metadata.columns.size(); i++) {
		const auto &field = metadata.columns[i].field_id;
		if (StringUtil::StartsWith(field, "customfield_")) {
			const auto number = std::stoull(field.substr(12));
			out.insert(
			    {VIRTUAL_COLUMN_START + number, TableColumn(duckdb_compat::FunctionName(field), metadata.types[i])});
		}
	}
	return out;
}

//! A result that is computed as it is fetched.
struct Stream {
#if DATAZOO_HTTP_DUCKDB_2
	QueryResultStream<ChunkFormat> result;
	Stream(Connection &con, const string &sql) : result(con.Submit(sql)) {
	}
	idx_t Fetch() {
		const auto chunk = result.Fetch();
		return chunk ? chunk->size() : 0;
	}
#else
	unique_ptr<QueryResult> result;
	Stream(Connection &con, const string &sql) : result(con.SendQuery(sql)) {
	}
	idx_t Fetch() {
		const auto chunk = result->HasError() ? nullptr : result->Fetch();
		return chunk ? chunk->size() : 0;
	}
#endif
};

using Ids = std::set<string>;

struct Db {
	Between between {Env("JIRA_MOCK_URL")};
	DuckDB db;
	Connection con;
	int short_pages = 5000;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	//! `in_pages`: 81 issues are 3 pages of ids and 3 blocks, so there is a first, a middle and a last request.
	explicit Db(bool in_pages = true) : db(nullptr, Config()), con(db) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterPing(loader);
		RegisterConversionFailures(loader);
		auto scan = IssueScan();
		scan.name = duckdb_compat::FunctionName("scan_issues");
#if DATAZOO_HTTP_DUCKDB_2
		scan.GetSignature().AddParameter(LogicalType::VARCHAR);
#else
		scan.arguments = {LogicalType::VARCHAR};
#endif
		scan.bind = BindTest;
		scan.get_virtual_columns = VirtualColumns;
		duckdb_compat::AddNamedParameter(scan, "projects", LogicalType::VARCHAR);
		duckdb_compat::AddNamedParameter(scan, "jql", LogicalType::VARCHAR);
		loader.RegisterFunction(scan);
		for (auto &table : LinkTables()) {
			auto links = table.function();
			links.name = duckdb_compat::FunctionName("scan_links");
#if DATAZOO_HTTP_DUCKDB_2
			links.GetSignature().AddParameter(LogicalType::VARCHAR);
#else
			links.arguments = {LogicalType::VARCHAR};
#endif
			links.bind = BindLinks;
			loader.RegisterFunction(links);
		}
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SET threads = 4");
		Control("reset", "{}");
		if (in_pages) {
			PagesOf(30);
		}
		Secret("j", between.Url());
		Secret("direct", Env("JIRA_MOCK_URL"));
	}
	//! LIMIT and count(*) reach the scan, as in the extension.
	void Hints() {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterOptimizer(loader);
	}
	void Secret(const string &name, const string &site, const string &token = "mock-token") {
		Do("CREATE OR REPLACE SECRET " + name + " (TYPE jira, SITE '" + site +
		   "', EMAIL 'admin@example.com', API_TOKEN '" + token + "')");
	}
	void PagesOf(int ids) {
		short_pages = ids;
		Control("config", "{\"max_id_page\": " + std::to_string(ids) + "}");
	}
	void Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
	}
	string One(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		for (auto &row : *result) {
			return row.template GetValue<string>(0);
		}
		return "no row";
	}
	//! The values of one column, with a space in between. (core_functions and its string_agg are not linked.)
	string Column(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		string out;
		for (auto &row : *result) {
			out += (out.empty() ? "" : " ") + row.template GetValue<string>(0);
		}
		return out;
	}
	string ErrorOf(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetErrorObject().RawMessage() : "no error";
	}
	void Control(const string &what, const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/" + what + "', '" + StringUtil::Replace(json, "'", "''") + "')");
	}
	void Reset() {
		Control("reset", "{}");
		PagesOf(short_pages);
	}
	void Faults(const string &json) {
		Control("faults", json);
	}
	void ForgetRequests() {
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
	int Asked(const string &path) {
		const auto log = One("SELECT jira_mock('GET', '/__mock/requests')");
		int n = 0;
		for (auto at = log.find("\"" + path + "\""); at != string::npos; at = log.find("\"" + path + "\"", at + 1)) {
			n++;
		}
		return n;
	}
	//! What the mock itself lists, in one request.
	Ids Truth(const string &jql) {
		Ids ids;
		const auto pages = short_pages;
		PagesOf(5000);
		con.context->RunFunctionInTransaction([&] {
			const auto site = SiteOf(*con.context, "direct");
			SearchRequest search;
			search.jql = jql;
			const auto doc = ReadJson(site->Send(*con.context, site->Api().Search(search)).body);
			size_t i, n;
			duckdb_yyjson::yyjson_val *issue;
			yyjson_arr_foreach(JsonMember(JsonRoot(doc), "issues"), i, n, issue) {
				ids.insert(JsonText(issue, "id"));
			}
		});
		PagesOf(pages);
		return ids;
	}
	//! The ids of a query, each of which must come once.
	bool Read(const string &sql, Ids &ids, string &error) {
		ids.clear();
		const auto result = con.Query(sql);
		if (result->HasError()) {
			error = result->GetErrorObject().RawMessage();
			return false;
		}
		idx_t rows = 0;
		for (auto &row : *result) {
			ids.insert(row.template GetValue<string>(0));
			rows++;
		}
		CHECK(rows == ids.size());
		return true;
	}
	Ids IdsOf(const string &sql) {
		Ids ids;
		string error;
		INFO(sql);
		if (!Read(sql, ids, error)) {
			FAIL(error);
		}
		return ids;
	}
};

string Fault(const string &path, int skip, const string &rest) {
	return "[{\"path\": \"" + path + "\", \"skip\": " + std::to_string(skip) + ", " + rest + "}]";
}

//! Of each `every` answers of this path the one at `at` names nobody, or this user.
Between::Changer NamedAs(const string &user, const string &path, int every = 1, int at = 0) {
	return [=](const string &answered, int n, Between::Response &response) {
		if (answered == path && n % every == at) {
			response.headers.erase("X-AACCOUNTID");
			if (!user.empty()) {
				response.set_header("X-AACCOUNTID", user);
			}
		}
	};
}

double SecondsSince(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

TEST_CASE("the scan brings every issue once", "[scan]") {
	Db db(GENERATE(false, true));
	const auto all = db.Truth("project IS NOT EMPTY");
	REQUIRE(all.size() == 81);
	for (auto streams : {"1", "4", "16"}) {
		INFO(streams);
		db.Do("SET jira_max_streams = " + string(streams));
		CHECK(db.IdsOf("SELECT id FROM scan_issues('j')") == all);
		CHECK(db.IdsOf("SELECT rowid FROM scan_issues('j')") == all);
		CHECK(db.One("SELECT count(*) FROM scan_issues('j')") == "81");
		CHECK(db.One("SELECT count(summary) FROM scan_issues('j')") == "81");
		CHECK(db.One("SELECT count(*) FROM (SELECT * FROM scan_issues('j'))") == "81");
	}
	CHECK(db.One("SELECT count(*) FROM jira_conversion_failures()") == "0");
	// ways to ask for no thread of the pool, and for one
	db.Do("SET threads = 1");
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j')") == all);
}

TEST_CASE("the rows come in the order of the listing", "[scan]") {
	Db db;
	db.PagesOf(7);
	const auto sorted = db.Column("SELECT id FROM scan_issues('j') ORDER BY created, key");
	CHECK(db.Column("SELECT id FROM scan_issues('j')") == sorted);
	CHECK(db.Column("SELECT id FROM scan_issues('j') LIMIT 12") == sorted.substr(0, 12 * 6 - 1));
}

TEST_CASE("only what the query needs is asked for", "[scan]") {
	Db db(false);
	const auto bodies = [&] {
		return db.One("SELECT jira_mock('GET', '/__mock/requests')");
	};
	db.Do("SELECT customfield_10016, story_points, key FROM scan_issues('j')");
	CHECK_THAT(bodies(), ContainsSubstring("\"fields\":[\"customfield_10016\"]"));
	CHECK_THAT(bodies(), ContainsSubstring("\"jql\":\"project IS NOT EMPTY ORDER BY created ASC, key ASC\""));
	// filled in twice, and the same
	CHECK(db.One("SELECT count(*) FROM scan_issues('j') WHERE customfield_10016 IS DISTINCT FROM story_points") == "0");
	CHECK(db.One("SELECT count(story_points) > 0 FROM scan_issues('j')") == "true");
	db.ForgetRequests();
	db.Do("SELECT count(*) FROM scan_issues('j', projects := '10001 SUP')");
	CHECK_THAT(bodies(), ContainsSubstring("\"fields\":[\"project\"]"));
	CHECK_THAT(bodies(), ContainsSubstring("\"jql\":\"project IN (10001) ORDER BY created ASC, key ASC\""));
}

TEST_CASE("the number of requests", "[scan]") {
	Db db(false);
	const auto counts = [&](const string &sql) {
		db.ForgetRequests();
		db.Do(sql);
		return std::to_string(db.Asked(SEARCH)) + " " + std::to_string(db.Asked(FETCH)) + " " +
		       std::to_string(db.Asked(MYSELF));
	};
	CHECK(counts("SELECT id FROM scan_issues('j')") == "1 1 1");
	CHECK(counts("SELECT id FROM scan_issues('j')") == "1 1 0");
	CHECK(counts("SELECT id FROM scan_issues('j') WHERE key = 'DEV-1'") == "0 1 0");
	CHECK(counts("SELECT id FROM scan_issues('j') WHERE key = 'NOSUCH-1'") == "0 1 0");
	CHECK(counts("SELECT id FROM scan_issues('j') WHERE key = 'no key'") == "0 0 0");
	db.Control("change", R"({"add_projects": ["AAA"]})");
	CHECK(counts("SELECT id FROM scan_issues('j', projects := '10003 AAA')") == "1 0 0");
	db.PagesOf(30);
	CHECK(counts("SELECT id FROM scan_issues('j')") == "3 3 0");
}

TEST_CASE("issues that the WHERE clause names are read without a search", "[scan]") {
	Db db;
	db.ForgetRequests();
	const auto keys = [&](const string &where) {
		return db.Column("SELECT key FROM scan_issues('j') WHERE " + where + " ORDER BY key");
	};
	CHECK(keys("key = 'DEV-1'") == "DEV-1");
	CHECK(keys("'DEV-1' = key") == "DEV-1");
	CHECK(keys("id = '10001'") == "DEV-1");
	CHECK(keys("key IN ('DEV-1', 'SUP-1', 'NOSUCH-1', 'x', NULL)") == "DEV-1 SUP-1");
	CHECK(keys("id IN ('10001', '10002', '10001', '0', '-1', '010001')") == "DEV-1 DEV-2");
	CHECK(keys("key = 'DEV-1' AND id = '10002'") == "");
	CHECK(keys("key = 'DEV-1' AND summary <> ''") == "DEV-1");
	CHECK(keys("key = 'dev-1'") == ""); // Jira finds it, SQL does not
	CHECK(db.Asked(SEARCH) == 0);
	// others go through the listing
	CHECK(keys("key = 'DEV-1' OR summary = 'no such'") == "DEV-1");
	CHECK(keys("lower(key) = 'dev-1'") == "DEV-1");
	CHECK(keys("key = 'dev-1' COLLATE NOCASE") == "DEV-1");
	CHECK(keys("id::BIGINT = 10001") == "DEV-1");
	CHECK(keys("key NOT IN ('DEV-1') AND key < 'DEV-11'") == "DEV-10");
	CHECK(db.One("SELECT count(*) FROM scan_issues('j', jql := 'project = SUP') WHERE key = 'DEV-1'") == "0");
	CHECK(db.Asked(SEARCH) > 0);
	db.ForgetRequests();
	db.Do("SET jira_pushdown = false");
	CHECK(keys("key = 'DEV-1'") == "DEV-1");
	CHECK(db.Asked(SEARCH) == 3);
}

TEST_CASE("two scans in one statement stay two scans", "[scan]") {
	Db db; // DuckDB 1.5 merges equal plans
	CHECK(db.Column("SELECT key FROM scan_issues('j') WHERE key = 'DEV-1' UNION ALL SELECT key FROM scan_issues('j') "
	                "WHERE key = "
	                "'DEV-2' ORDER BY key") == "DEV-1 DEV-2");
	CHECK(db.One("SELECT (SELECT count(*) FROM scan_issues('j') WHERE key = 'DEV-1') + (SELECT count(*) FROM "
	             "scan_issues('j') WHERE key IN ('DEV-2', 'DEV-3')) + (SELECT count(*) FROM scan_issues('j'))") ==
	      "84");
}

TEST_CASE("many keys in several blocks, two of them of one issue", "[scan]") {
	Db db;
	db.Control("change", R"([{"move": "SUP-2", "to": "DEV"}])");
	// description: blocks of 200, so the new key and the old one are in different answers
	string keys;
	for (int i = 1; i <= 250; i++) {
		keys += "'DEV-" + std::to_string(i) + "', ";
	}
	keys += "'SUP-2'";
	db.ForgetRequests();
	const auto ids =
	    db.IdsOf("SELECT id FROM scan_issues('j') WHERE coalesce(description, '') <> 'x' AND key IN (" + keys + ")");
	CHECK(db.Asked(FETCH) == 2);
	CHECK(ids == db.Truth("project = DEV"));
}

TEST_CASE("PROJECTS holds on every way", "[scan]") {
	Db db;
	const string dev = "scan_issues('j', projects := '10000 DEV')";
	CHECK(db.IdsOf("SELECT id FROM " + dev) == db.Truth("project = DEV"));
	CHECK(db.One("SELECT count(*) FROM " + dev + " WHERE key = 'HR-1'") == "0");
	CHECK(db.One("SELECT count(*) FROM " + dev + " WHERE key IN ('HR-1', 'DEV-1')") == "1");
	const auto hr = db.One("SELECT id FROM scan_issues('j') WHERE key = 'HR-1'");
	CHECK(db.One("SELECT count(*) FROM " + dev + " WHERE id = '" + hr + "'") == "0");
	// not even in an error or by its number
	CHECK(db.One("SELECT count(*) FROM scan_issues('j', projects := '10000 DEV,10001 SUP')") ==
	      std::to_string(db.Truth("project IN (DEV, SUP)").size()));
}

TEST_CASE("an issue that moves out of PROJECTS between listing and fetching", "[scan]") {
	Db db;
	const auto before = db.Truth("project = SUP");
	const auto moved = db.One("SELECT id FROM scan_issues('j') WHERE key = 'SUP-2'");
	const auto sup = "SELECT id FROM scan_issues('j', projects := '10001 SUP')";
	db.Faults(Fault(FETCH, 0, R"("do": {"move": "SUP-2", "to": "HR"})"));
	auto expected = before;
	expected.erase(moved);
	CHECK(db.IdsOf(sup) == expected);
	// without PROJECTS it is there, with its new key
	db.Reset();
	db.Faults(Fault(FETCH, 0, R"("do": {"move": "SUP-2", "to": "HR"})"));
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j')").size() == 81);
	CHECK(db.One("SELECT count(*) FROM scan_issues('j') WHERE key LIKE 'HR-%' AND id = '" + moved + "'") == "1");
	// moved while the pages are listed: it is neither lost nor there twice
	db.Reset();
	db.Faults(Fault(SEARCH, 1, R"("do": {"move": "SUP-2", "to": "DEV"})"));
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j')").size() == 81);
}

TEST_CASE("an issue that is deleted meanwhile is left out, the others are not", "[scan]") {
	Db db;
	const auto gone = db.One("SELECT id FROM scan_issues('j') WHERE key = 'SUP-3'");
	auto expected = db.Truth("project IS NOT EMPTY");
	expected.erase(gone);
	const string path = GENERATE(as<string> {}, SEARCH, FETCH);
	const int skip = GENERATE(0, 1, 2);
	INFO(path << " " << skip);
	db.Faults(Fault(path, skip, R"("do": {"delete": "SUP-3"})"));
	auto ids = db.IdsOf("SELECT id FROM scan_issues('j')");
	ids.erase(gone); // read before it was deleted
	CHECK(ids == expected);
}

TEST_CASE("every fault at every request: an error or all rows", "[scan][faults]") {
	const string query = GENERATE(as<string> {}, ISSUE_ROWS, LINK_ROWS);
	Db db;
	const auto all = query == ISSUE_ROWS ? db.Truth("project IS NOT EMPTY") : db.IdsOf(query);
	REQUIRE(all.size() == (query == ISSUE_ROWS ? 81 : 8));
	struct Case {
		string fault;
		bool passes;  //!< asked again, all rows come
		string error; //!< a part of it
	};
	const string again = R"(, "headers": {"Retry-After": "0"})";
	const std::vector<Case> cases {
	    {R"("status": 429)" + again, true, ""},
	    {R"("status": 502)" + again, true, ""},
	    {R"("status": 503)" + again, true, ""},
	    {R"("status": 504)" + again, true, ""},
	    {R"("status": 503, "times": 100)" + again, false, "Jira 503 on POST"},
	    {R"("status": 504, "times": 100)" + again, false, "Jira 504 on POST"},
	    {R"("drop": "before")", true, ""},
	    {R"("drop": "after")", true, ""},
	    {R"("drop": "after", "times": 100)", false, "Jira did not answer POST"},
	    {R"("status": 400)", false, "Jira 400 on POST"},
	    {R"("status": 401)", false, "Jira 401 on POST"},
	    {R"("status": 403)", false, "Jira 403 on POST"},
	    {R"("status": 404)", false, "Jira 404 on POST"},
	    {R"("status": 410)", false, "Jira 410 on POST"},
	    {R"("status": 500)", false, "Jira 500 on POST"},
	    {R"("status": 302)", false, "Jira 302 on POST"},
	    {R"("html": "<html>Log in</html>")", false, "Check SITE of secret 'j'"},
	    {R"("cut": 0)", false, "the answer is empty"},
	    {R"("cut": 40)", false, "the answer is not valid JSON"},
	    {R"("set": {"issues": null})", false, "the answer has no list 'issues'"},
	    {R"("set": {"issues": {}})", false, "the answer has no list 'issues'"},
	    {R"("set": {"issues": [{"key": "DEV-1"}]})", false, "has no usable id"},
	    {R"("revoke": true)", false, REJECTED},
	};
	db.Do("SET jira_max_retries = 1");
	for (auto streams : {"1", "4", "16"}) {
		db.Do("SET jira_max_streams = " + string(streams));
		for (auto path : {SEARCH, FETCH}) {
			for (int skip = 0; skip < 3; skip++) {
				for (auto &c : cases) {
					INFO(streams << " streams, " << path << " after " << skip << ": " << c.fault);
					db.Reset();
					db.Faults(Fault(path, skip, c.fault));
					Ids ids;
					string error;
					const bool complete = db.Read(query, ids, error);
					INFO(error);
					if (complete != c.passes) { // was the fault met, and by whom?
						UNSCOPED_INFO("the mock got: " << db.One("SELECT jira_mock('GET', '/__mock/requests')"));
					}
					CHECK(complete == c.passes);
					if (complete) {
						CHECK(ids == all);
					} else {
						CHECK_THAT(error, ContainsSubstring(c.error));
					}
				}
			}
		}
	}
}

TEST_CASE("a search that ends early, repeats itself or warns", "[scan][faults]") {
	Db db;
	const auto error = [&](int skip, const string &fault) {
		db.Faults(Fault(SEARCH, skip, fault));
		return db.ErrorOf("SELECT id FROM scan_issues('j')");
	};
	for (int skip = 0; skip < 2; skip++) {
		const auto page = std::to_string(skip + 1);
		CHECK_THAT(
		    error(skip, R"("set": {"nextPageToken": null})"),
		    Is("Jira's search ended early: page " + page +
			   " says that more follow (isLast is false) but has no nextPageToken; the result would be incomplete"));
		CHECK_THAT(error(skip, R"("set": {"nextPageToken": null, "isLast": null})"),
		           ContainsSubstring("does not say that it is the last one"));
	}
	CHECK_THAT(error(2, R"("set": {"isLast": null})"), ContainsSubstring("does not say that it is the last one"));
	for (int skip = 0; skip < 3; skip++) {
		CHECK_THAT(error(skip, R"("set": {"warnings": ["The result was cut short."]})"),
		           Is("Jira's search gave a warning, so its result may be incomplete: The result was cut short."));
	}
	CHECK_THAT(error(1, R"("set": {"issues": [{"id": "10001"}, {"id": "10002"}]})"),
	           Is("Jira's search runs in a loop: page 2 has only issues that were listed before"));
	db.between.Change([](const string &path, int n, Between::Response &response) {
		if (path == SEARCH) {
			response.status = 200; // the mock does not know these tokens
			response.set_content("{\"issues\": [], \"isLast\": false, \"nextPageToken\": \"t" + std::to_string(n) +
			                         "\"}",
			                     "application/json");
		}
	});
	CHECK_THAT(db.ErrorOf("SELECT id FROM scan_issues('j')"),
	           Is("Jira's search does not end: 100 pages one after another have no issues and say that more follow"));
}

TEST_CASE("issues that Jira cannot deliver now are asked for again", "[scan][faults]") {
	Db db;
	const auto all = db.Truth("project IS NOT EMPTY");
	const string sql = "SELECT id FROM scan_issues('j')";
	const string some = R"("issue_errors": ["DEV-1", "DEV-2", "SUP-3", "SUP-30"], "message": "Try again.")";
	for (auto streams : {"1", "4", "16"}) {
		db.Do("SET jira_max_streams = " + string(streams));
		for (auto times : {"1", "2"}) {
			db.Faults(Fault(FETCH, 0, some + ", \"times\": " + times));
			CHECK(db.IdsOf(sql) == all);
		}
	}
	const auto id = db.One("SELECT id FROM scan_issues('j') WHERE key = 'DEV-1'");
	db.Faults(Fault(FETCH, 0, R"("issue_errors": ["DEV-1"], "message": "Try again.", "times": 1000)"));
	const auto error = "Jira could not deliver issue " + id +
	                   ", although asked several times: Try again. Without it the result would be incomplete. Run the "
	                   "statement again later";
	CHECK_THAT(db.ErrorOf(sql), Is(error));
	CHECK_THAT(db.ErrorOf(sql + " WHERE key = 'DEV-1'"), Is(error));
	CHECK_THAT(db.ErrorOf(sql + " WHERE id = '" + id + "'"), Is(error));
	CHECK(db.One("SELECT count(*) FROM scan_issues('j') WHERE key = 'DEV-2'") == "1");
	// by key, one time
	db.Faults(Fault(FETCH, 0, R"("issue_errors": ["DEV-1"], "message": "Try again.")"));
	CHECK(db.IdsOf(sql + " WHERE key IN ('DEV-1', 'DEV-2')").size() == 2);
}

TEST_CASE("a block that is too heavy is halved, not repeated", "[scan][faults]") {
	Db db(false);
	const auto all = db.Truth("project IS NOT EMPTY");
	db.ForgetRequests();
	db.Faults(Fault(FETCH, 0, R"("status": 504, "times": 2)"));
	const auto start = std::chrono::steady_clock::now();
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j')") == all);
	CHECK(SecondsSince(start) < 1); // no pause: the smaller block is another request
	CHECK(db.Asked(FETCH) == 5);    // 81, 41, 21, 20, 40
	// a single issue cannot be halved, so it is repeated like anything else
	db.ForgetRequests();
	db.Faults(Fault(FETCH, 0, R"("status": 504, "times": 2, "headers": {"Retry-After": "0"})"));
	CHECK(db.One("SELECT count(*) FROM scan_issues('j') WHERE key = 'DEV-1'") == "1");
	CHECK(db.Asked(FETCH) == 3);
	// a search neither
	db.ForgetRequests();
	db.Faults(Fault(SEARCH, 0, R"("status": 504, "times": 2, "headers": {"Retry-After": "0"})"));
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j')") == all);
	CHECK(db.Asked(SEARCH) == 3);
}

// Takes a minute: the time-out of the transport.
TEST_CASE("a block that takes as long as the time-out is halved", "[.slow]") {
	Db db(false);
	const auto all = db.Truth("project IS NOT EMPTY");
	db.ForgetRequests();
	db.Faults(Fault(FETCH, 0, R"("delay_ms": 62000)"));
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j')") == all);
	CHECK(db.Asked(FETCH) == 3);
}

TEST_CASE("half a character costs no row", "[scan][faults]") {
	Db db;
	const string issue = R"({"id": "10001", "key": "DEV-1", "fields": {"summary": "Pump \ud83d stops"}})";
	db.Faults(Fault(FETCH, 0, R"("set": {"issues": [)" + issue + "]}"));
	CHECK(db.One("SELECT summary FROM scan_issues('j') WHERE key = 'DEV-1'") == "Pump \xEF\xBF\xBD stops");
}

TEST_CASE("a value that does not fit is noted once, under the name of its column", "[scan][faults]") {
	Db db;
	const string issue = R"({"id": "10001", "key": "DEV-1", "fields": {"customfield_10016": "many"}})";
	db.Faults(Fault(FETCH, 0, R"("set": {"issues": [)" + issue + "]}"));
	CHECK(
	    db.One("SELECT story_points IS NULL AND customfield_10016 IS NULL FROM scan_issues('j') WHERE key = 'DEV-1'") ==
	    "true");
	CHECK(db.Column(
	          "SELECT table_name || ' ' || column_name || ' ' || id || ' ' || value FROM jira_conversion_failures()") ==
	      "issues story_points 10001 \"many\"");
}

TEST_CASE("every answer names the user, or /myself is asked", "[scan][login]") {
	Db db;
	const string sql = "SELECT id FROM scan_issues('j')";
	db.Do(sql); // from now on /myself is known
	const auto asked = [&] {
		const auto n = db.Asked(MYSELF);
		db.ForgetRequests();
		return n;
	};
	asked();
	const string path = GENERATE(as<string> {}, SEARCH, FETCH);
	const int at = GENERATE(0, 1, 2);
	db.between.Change(NamedAs("", path, 3, at));
	INFO(path << " " << at);
	db.Do(sql); // so that n % 3 is the request of a scan
	asked();
	// a proxy removed the name
	CHECK(db.IdsOf(sql).size() == 81);
	CHECK(asked() == 1); // also for a block that brought all issues: fields can be missing in them
	// the token was revoked, and nothing on the answer says so
	db.Faults(Fault(MYSELF, 0, R"("revoke": true)"));
	CHECK_THAT(db.ErrorOf(sql), ContainsSubstring("Jira 401 on GET /rest/api/3/myself"));
	db.Reset();
	db.between.Change(NamedAs("712020:a0000002", path, 3, at));
	CHECK_THAT(db.ErrorOf(sql), Is("Jira answered as another user than the one of secret 'j'. Run the statement again, "
	                               "and check that no proxy keeps answers for others"));
}

TEST_CASE("the list of fields names the user, or /myself is asked", "[metadata][login]") {
	Db db;
	const auto read = [&]() -> string {
		try {
			db.con.context->RunFunctionInTransaction([&] {
				auto &context = *db.con.context;
				MetadataOf(context, *SiteOf(context, "j"), RichText::TEXT, true);
			});
		} catch (std::exception &e) {
			return ErrorData(e).RawMessage();
		}
		return "";
	};
	db.con.context->RunFunctionInTransaction([&] { SiteOf(*db.con.context, "j")->Me(*db.con.context); }); // as ATTACH
	CHECK(read().empty());
	CHECK(db.Asked(MYSELF) == 1); // the answer names the user
	db.between.Change(NamedAs("", FIELDS));
	CHECK(read().empty());
	CHECK(db.Asked(MYSELF) == 2);
	db.Faults(Fault(MYSELF, 0, R"("revoke": true)"));
	CHECK_THAT(read(), ContainsSubstring("Jira 401 on GET /rest/api/3/myself"));
	db.Reset();
	db.between.Change(NamedAs("712020:a0000002", FIELDS));
	CHECK_THAT(read(), ContainsSubstring("Jira answered as another user"));
}

TEST_CASE("half a character in the name of a field", "[metadata]") {
	Db db;
	db.between.Change([](const string &path, int, Between::Response &response) {
		if (path == FIELDS) {
			response.set_content(R"([{"id": "summary", "name": "Text \ud83d", "schema": {"type": "string"}}])",
			                     "application/json");
		}
	});
	db.con.context->RunFunctionInTransaction([&] {
		auto &context = *db.con.context;
		const auto metadata = MetadataOf(context, *SiteOf(context, "j"), RichText::TEXT, true);
		CHECK(metadata->columns.size() == 3);
	});
}

TEST_CASE("issues that a block does not bring are gone only if the login holds", "[scan][login]") {
	Db db;
	const string sql = "SELECT id FROM scan_issues('j') WHERE key IN ('DEV-1', 'NOSUCH-1')";
	db.between.Change(NamedAs("", FETCH));
	CHECK(db.IdsOf(sql).size() == 1);
	CHECK(db.Asked(MYSELF) == 2); // at the start, and after the block
	db.Faults(Fault(MYSELF, 0, R"("revoke": true)"));
	CHECK_THAT(db.ErrorOf(sql), ContainsSubstring("Jira 401 on GET /rest/api/3/myself"));
	db.Reset();
	db.between.Change(NamedAs("712020:a0000002", FETCH));
	CHECK_THAT(db.ErrorOf(sql), ContainsSubstring("Jira answered as another user"));
}

TEST_CASE("LIMIT stops the scan", "[scan]") {
	Db db;
	db.PagesOf(3); // 27 pages, 27 blocks
	db.Do("SET jira_max_streams = 2");
	db.ForgetRequests();
	CHECK(db.One("SELECT count(*) FROM (SELECT id FROM scan_issues('j') LIMIT 1)") == "1");
	CHECK(db.Asked(FETCH) <= 6);
	CHECK(db.Asked(SEARCH) <= 8);
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	CHECK(db.Asked(FETCH) <= 6); // and nothing goes on behind it
}

TEST_CASE("a LIMIT shows no row before the login is proven", "[scan][login]") {
	Db db(false);
	db.Hints();
	const string where = GENERATE(as<string> {}, "", " WHERE key IN ('DEV-1', 'DEV-2')", " WHERE summary <> 'x'");
	const auto sql = "SELECT id, summary FROM scan_issues('j')" + where + " LIMIT 1";
	INFO(sql);
	db.Do(sql); // from now on /myself is known
	db.between.Change([](const string &path, int, Between::Response &response) {
		if (path == SEARCH || path == FETCH) {
			response.headers.erase("X-AACCOUNTID");
		}
	});
	db.ForgetRequests();
	db.Do(sql);
	CHECK(db.Asked(MYSELF) >= 1);
	// the token was revoked: whoever is not logged in may see an issue without some of its fields
	db.Faults(Fault(MYSELF, 0, R"("revoke": true)"));
	CHECK_THAT(db.ErrorOf(sql), ContainsSubstring("The site rejected the login of secret 'j'"));
	db.Reset();
	db.between.Change(NamedAs("712020:a0000002", where.empty() ? SEARCH : FETCH));
	CHECK_THAT(db.ErrorOf(sql), ContainsSubstring("Jira answered as another user"));
}

TEST_CASE("a page of whole issues that is too heavy is halved, not repeated", "[scan][faults]") {
	Db db(false);
	db.Hints();
	const string sql = "SELECT id, summary FROM scan_issues('j') LIMIT 100";
	const auto all = db.IdsOf(sql);
	REQUIRE(all.size() == 81);
	db.ForgetRequests();
	db.Faults(Fault(SEARCH, 0, R"("status": 504, "times": 2)"));
	const auto start = std::chrono::steady_clock::now();
	CHECK(db.IdsOf(sql) == all);
	CHECK(SecondsSince(start) < 1);
	CHECK(db.Asked(SEARCH) == 6); // of 100, 50, then four of 25
	// ids alone are light: repeated like anything else
	db.ForgetRequests();
	db.Faults(Fault(SEARCH, 0, R"("status": 504, "times": 2, "headers": {"Retry-After": "0"})"));
	CHECK(db.One("SELECT count(*) FROM scan_issues('j')") == "81");
	CHECK(db.Asked(SEARCH) == 3);
}

TEST_CASE("a statement that starts long after it was planned looks at the names again", "[scan][names]") {
	Db db(false);
	db.Do("PREPARE done AS SELECT key FROM scan_issues('j') WHERE status.name = 'Done' AND key LIKE 'SUP-1%' ORDER BY "
	      "key");
	const auto before = db.Column("EXECUTE done");
	// a new status of the same name: its issues match too
	db.Control("change", R"({"add_status": "Done", "category": "done", "issues": ["SUP-1"]})");
	names_seconds_ahead = 61;
	CHECK(db.Column("EXECUTE done") == db.Column("SELECT key FROM scan_issues('j') WHERE concat(status.name, '') = "
	                                             "'Done' AND key LIKE 'SUP-1%' ORDER BY key"));
	CHECK(db.Column("EXECUTE done") != before);
	// pushdown that was switched off meanwhile
	db.Do("SET jira_pushdown = false");
	db.ForgetRequests();
	db.Do("EXECUTE done");
	CHECK_THAT(db.One("SELECT jira_mock('GET', '/__mock/requests')"), !ContainsSubstring("status IN"));
}

TEST_CASE("planning can be interrupted while a list of names is read", "[scan][names]") {
	Db db(false);
	db.Do("SELECT id FROM scan_issues('j')");
	const string sql = GENERATE(as<string> {}, "EXPLAIN SELECT id FROM scan_issues('j') WHERE status.name = 'Done'",
	                            "PREPARE p AS SELECT id FROM scan_issues('j') WHERE status.name = 'Done'",
	                            "SELECT id FROM scan_issues('j') WHERE status.name = 'Done'");
	INFO(sql);
	db.Faults(Fault("/rest/api/3/status", 0, R"("delay_ms": 5000)"));
	const auto start = std::chrono::steady_clock::now();
	std::thread stop([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(700));
		db.con.Interrupt();
	});
	const auto error = db.ErrorOf(sql);
	stop.join();
	CHECK_THAT(error, ContainsSubstring("Interrupt"));
	CHECK(SecondsSince(start) < 3);
	// nothing of it stays behind
	db.Do(StringUtil::Replace(sql, "PREPARE p ", "PREPARE q "));
}

TEST_CASE("a consumer that does not fetch stops the requests", "[scan]") {
	Db db;
	db.PagesOf(3);
	db.Do("SET streaming_buffer_size = '1KB'");
	db.Do("SET jira_max_streams = 2");
	db.ForgetRequests();
	Connection other(db.db);
	const auto asked = [&] {
		const auto result = other.Query("SELECT jira_mock('GET', '/__mock/requests')");
		string log;
		for (auto &row : *result) {
			log = row.template GetValue<string>(0);
		}
		int n = 0;
		for (auto at = log.find(string("\"") + FETCH); at != string::npos;
		     at = log.find(string("\"") + FETCH, at + 1)) {
			n++;
		}
		return n;
	};
	Stream result(db.con, "SELECT id, summary, description FROM scan_issues('j')");
	auto rows = result.Fetch();
	CHECK(rows > 0);
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
#if DATAZOO_HTTP_DUCKDB_2 // 1.5 runs a small result to its end first; [.large] shows that a large one waits there too
	CHECK(asked() < 20);
#endif
	while (const auto more = result.Fetch()) {
		rows += more;
	}
	CHECK(rows == 81);
	CHECK(asked() == 27);
}

TEST_CASE("an interrupt ends a scan that waits for an answer", "[scan]") {
	const string query = GENERATE(as<string> {}, ISSUE_ROWS, LINK_ROWS);
	Db db;
	const string path = GENERATE(as<string> {}, SEARCH, FETCH);
	db.Faults(Fault(path, 1, R"("delay_ms": 6000, "times": 100)"));
	std::thread interrupt([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		db.con.Interrupt();
	});
	const auto start = std::chrono::steady_clock::now();
	const auto result = db.con.Query(query);
	const auto took = SecondsSince(start);
	interrupt.join();
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	CHECK(took > 0.4);
	CHECK(took < 2);
}

TEST_CASE("a scan that is no longer needed does not wait for its requests", "[scan]") {
	Db db;
	db.Faults(Fault(SEARCH, 1, R"("delay_ms": 6000, "times": 100)"));
	auto start = std::chrono::steady_clock::now();
	CHECK(db.IdsOf("SELECT id FROM scan_issues('j') LIMIT 1").size() == 1);
	CHECK(SecondsSince(start) < 2);
#if DATAZOO_HTTP_DUCKDB_2 // 1.5 runs a small result to its end before it hands out the first row
	start = std::chrono::steady_clock::now();
	{
		Connection other(db.db);
		Stream thrown_away(other, "SELECT id FROM scan_issues('j')");
	}
	CHECK(SecondsSince(start) < 2);
#endif
}

// Against a mock with 100,000 issues more: JIRA_MOCK_ISSUES says how many it has.
TEST_CASE("a large site: time and memory", "[.large]") {
	Db db(false);
	const auto memory = [] { // the most that this process had until now, in MB
		std::ifstream status("/proc/self/status");
		string line;
		while (std::getline(status, line) && !StringUtil::StartsWith(line, "VmHWM")) {
		}
		return std::stoi(line.substr(6)) / 1024;
	};
	const auto run = [&](const string &what, const std::function<string()> &query) {
		const auto start = std::chrono::steady_clock::now();
		CHECK(query() == Env("JIRA_MOCK_ISSUES"));
		WARN(what << ": " << SecondsSince(start) << " s, " << memory() << " MB");
	};
	WARN("before: " << memory() << " MB");
	run("a consumer that waits 5 s", [&] {
		Stream result(db.con, "SELECT * FROM scan_issues('j')");
		auto rows = result.Fetch();
		std::this_thread::sleep_for(std::chrono::seconds(5));
		WARN("after the wait: " << memory() << " MB");
		while (const auto more = result.Fetch()) {
			rows += more;
		}
		return std::to_string(rows);
	});
	run("ids", [&] { return db.One("SELECT count(DISTINCT id) FROM scan_issues('j')"); });
	run("five fields", [&] {
		return db.One(
		    "SELECT count(DISTINCT id || coalesce(summary, '') || status.name || coalesce(assignee.name, '') || "
		    "project.key || updated::VARCHAR) FROM scan_issues('j')");
	});
}

TEST_CASE("the login of a prepared statement is the present one", "[scan][login]") {
	Db db;
	auto prepared = db.con.Prepare("SELECT count(*) FROM scan_issues('j')");
	REQUIRE_FALSE(prepared->HasError());
	const auto run = [&] {
		vector<Value> none;
		const auto result = prepared->Execute(none);
		return result->HasError() ? result->GetErrorObject().RawMessage() : string("no error");
	};
	CHECK(run() == "no error");
	db.Secret("j", db.between.Url(), "old");
	CHECK_THAT(run(), ContainsSubstring("Jira 401 on GET /rest/api/3/myself"));
	db.Do("DROP SECRET j");
	CHECK_THAT(run(), Is("jira: no secret named 'j' of TYPE jira"));
	db.Secret("j", db.between.Url());
	CHECK(run() == "no error");
	db.Do("SET enable_external_access = false");
	CHECK_THAT(run(), Is("Jira cannot be reached: enable_external_access is false in this session"));
}

TEST_CASE("many scans at the same time", "[scan]") {
	Db db;
	std::atomic<int> wrong {0};
	std::vector<std::thread> threads;
	for (int t = 0; t < 6; t++) {
		threads.emplace_back([&, t] {
			Connection con(db.db);
			for (int i = 0; i < 5; i++) {
				const auto limit = (t + i) % 3 == 0;
				const auto result = con.Query(string("SELECT id, summary, story_points FROM scan_issues('j')") +
				                              (limit ? " LIMIT 5" : ""));
				idx_t rows = 0;
				if (!result->HasError()) {
					for (auto &row : *result) {
						(void)row;
						rows++;
					}
				}
				wrong += rows != (limit ? 5 : 81);
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(wrong == 0);
}
