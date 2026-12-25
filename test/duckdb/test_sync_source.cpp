// What jira_sync asks Jira besides the scans (jira_sync_source.hpp), and above all: when an issue may count as not
// there. Against the mock: test/duckdb/run.sh.
#include "jira_json.hpp"
#include "jira_register.hpp"
#include "jira_sync_plan.hpp"
#include "jira_sync_source.hpp"

#include "duckdb/main/extension/extension_loader.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <thread>

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::StartsWith;

namespace {

using Ids = duckdb::vector<string>;
using IdsFound = std::set<string>;

constexpr const char *MYSELF = "/rest/api/3/myself";
constexpr const char *FIELDS = "/rest/api/3/field";
constexpr const char *PARSE = "/rest/api/3/jql/parse";
constexpr const char *SEARCH = "/rest/api/3/search/jql";
constexpr const char *FETCH = "/rest/api/3/issue/bulkfetch";
constexpr const char *PROJECTS = "/rest/api/3/project/search";
constexpr const char *DEV = "10000", *SUP = "10001", *HR = "10002", *OLD = "9000"; // seed.py

constexpr const char *ANOTHER_USER =
    "Jira answered as another user than the one of secret 'j'. Run the statement again, and check that no proxy keeps "
    "answers for others";
constexpr const char *AS_NOBODY = "Jira answered as if nobody had logged in. The site rejected the login of secret "
                                  "'j'. Check its EMAIL and API_TOKEN; "
                                  "a token can be expired or revoked";
constexpr const char *NO_CLOCK = "jira_sync: Jira's answer has no readable Date header, and without Jira's clock a run "
                                 "could miss changes. A proxy may have removed it";

auto Is(const string &text) {
	return Catch::Matchers::Equals(text);
}

string WithoutUser(const string &path) {
	return "Jira's answer to " + path +
	       " does not name the user of secret 'j', as if nobody had logged in, so issues could be missing. Run the "
	       "statement again";
}

//! A request that the mock got.
struct Asked {
	string method, path, query;
	size_t ids = 0, reconcile = 0; //!< how many it names
};

struct Source {
	DuckDB db;
	Connection con;
	Attached attached;
	SyncStart start;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	Source() : db(nullptr, Config()), con(db) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterPing(loader);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SELECT jira_mock('POST', '/__mock/reset')");
		const auto url = std::getenv("JIRA_MOCK_URL");
		Do("CREATE SECRET j (TYPE jira, SITE '" + string(url ? url : "") +
		   "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
		In([&](ClientContext &context) { attached.site = SiteOf(context, "j"); });
		attached.name = "j";
	}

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
	void Post(const string &control, const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/" + control + "', '" + StringUtil::Replace(json, "'", "''") + "')");
	}
	void Change(const string &json) {
		Post("change", json);
	}
	//! One fault for this path: its members without the braces.
	void Fault(const string &path, const string &members) {
		Post("faults", R"([{"path": ")" + path + R"(", )" + members + "}]");
	}
	void Forget() {
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
	std::vector<Asked> Log() {
		const auto doc = ReadJson(Do("SELECT jira_mock('GET', '/__mock/requests')"));
		std::vector<Asked> log;
		size_t i, n;
		duckdb_yyjson::yyjson_val *entry;
		yyjson_arr_foreach(JsonRoot(doc), i, n, entry) {
			const auto body = JsonMember(entry, "body");
			Asked asked;
			asked.method = JsonText(entry, "method");
			asked.path = JsonText(entry, "path");
			asked.query = JsonText(body, "jql");
			asked.ids = duckdb_yyjson::yyjson_arr_size(JsonMember(body, "issueIdsOrKeys"));
			asked.reconcile = duckdb_yyjson::yyjson_arr_size(JsonMember(body, "reconcileIssues"));
			log.push_back(asked);
		}
		return log;
	}
	std::vector<string> Paths() {
		std::vector<string> paths;
		for (auto &asked : Log()) {
			paths.push_back(asked.path);
		}
		return paths;
	}
	size_t Count(const string &path) {
		const auto paths = Paths();
		return static_cast<size_t>(std::count(paths.begin(), paths.end(), path));
	}

	//! As a table function would: inside a transaction of this connection.
	void In(const std::function<void(ClientContext &)> &what) {
		con.context->RunFunctionInTransaction([&] { what(*con.context); });
	}
	string ErrorOf(const std::function<void()> &what) {
		try {
			what();
		} catch (std::exception &e) {
			return ErrorData(e).RawMessage();
		}
		return "no error";
	}

	Source &Begin(const string &query = "") {
		In([&](ClientContext &context) { start = BeginSync(context, attached, query, SplitJql(query)); });
		return *this;
	}
	//! PROJECTS: SUP alone.
	static ProjectScope Support() {
		ProjectScope scope;
		scope.ids = {SUP};
		scope.keys = {"SUP"};
		return scope;
	}
	Ids List(const string &query = "", const ProjectScope &scope = ProjectScope()) {
		Ids ids;
		In([&](ClientContext &context) {
			ListIssueIds(context, start, scope, SplitJql(query), [&](const std::vector<std::string> &page) {
				CHECK_FALSE(page.empty());
				ids.insert(ids.end(), page.begin(), page.end());
			});
		});
		return ids;
	}
	std::map<string, FoundIssue> Fetch(const Ids &ids) {
		std::map<string, FoundIssue> found;
		In([&](ClientContext &context) { found = FetchExisting(context, start, ids); });
		return found;
	}
	IdsFound Find(const Ids &ids, const string &query = "", const ProjectScope &scope = ProjectScope()) {
		IdsFound found;
		In([&](ClientContext &context) { found = FindReconciled(context, start, scope, SplitJql(query), ids); });
		return found;
	}
	std::map<string, SeenProject> Projects() {
		std::map<string, SeenProject> projects;
		In([&](ClientContext &context) { projects = ProjectsNow(context, start); });
		return projects;
	}
	string IdOf(const string &key) {
		string id;
		In([&](ClientContext &context) {
			auto &site = *attached.site;
			const auto answer = site.Send(context, site.Api().Fetch({key}, {"summary"}));
			const auto doc = ReadJson(answer.body);
			id = JsonText(duckdb_yyjson::yyjson_arr_get(JsonMember(JsonRoot(doc), "issues"), 0), "id");
		});
		REQUIRE_FALSE(id.empty());
		return id;
	}
	//! What the proofs together say about an issue that the run did not find.
	Fate Judge(const string &id, const string &query = "", const ProjectScope &scope = ProjectScope()) {
		const auto fetched = Fetch({id});
		const auto matches = Find({id}, query, scope);
		const auto projects = Projects();
		Evidence evidence {};
		evidence.matches = matches.count(id) > 0;
		if (const auto found = fetched.find(id); found != fetched.end()) {
			const auto project = projects.find(found->second.project_id);
			evidence.fetched = true;
			evidence.in_scope = scope.Allows(found->second.project_id);
			evidence.archived = found->second.archived || (project != projects.end() && project->second.archived);
		}
		return FateOf(evidence, !query.empty());
	}
};

bool Has(const Ids &ids, const string &id) {
	return std::find(ids.begin(), ids.end(), id) != ids.end();
}

//! Ids that no issue has.
Ids Invented(size_t count) {
	Ids ids;
	for (size_t i = 0; i < count; i++) {
		ids.push_back(std::to_string(900000 + i));
	}
	return ids;
}

int64_t LocalMicros() {
	const auto now = std::chrono::system_clock::now().time_since_epoch();
	return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}

} // namespace

// ------------------------------------------------------------------ the start

TEST_CASE("a run begins with /myself, then the fields, then the query", "[sync_source][begin]") {
	Source source;
	source.Begin("project = SUP");
	CHECK(source.start.me.account_id == "712020:a0000001");
	CHECK(source.start.names_user);
	CHECK(source.start.metadata->columns.size() > 20);
	CHECK(source.Paths() == std::vector<string> {MYSELF, FIELDS, PARSE});
	// the next run believes nothing that this one was told
	source.Forget();
	source.Begin();
	CHECK(source.Paths() == std::vector<string> {MYSELF, FIELDS});
}

TEST_CASE("the clock is Jira's, however wrong", "[sync_source][begin][clock]") {
	Source source;
	const int64_t second = 1000000;
	for (const int64_t offset : {0, -7200, 7200, 400 * 86400}) {
		source.Post("config", "{\"clock_offset\": " + std::to_string(offset) + "}");
		const auto before = LocalMicros();
		source.Begin();
		INFO(offset);
		CHECK(source.start.server_time >= before + (offset - 2) * second);
		CHECK(source.start.server_time <= LocalMicros() + (offset + 2) * second);
	}
}

TEST_CASE("without a readable Date nothing else is asked", "[sync_source][begin][clock]") {
	Source source;
	for (auto fault : {R"("no_date": true)", R"("headers": {"Date": "yesterday"})",
	                   R"("headers": {"Date": "2027-01-05T09:30:45Z"})"}) {
		INFO(fault);
		source.Forget();
		source.Fault(MYSELF, fault);
		CHECK_THAT(source.ErrorOf([&] { source.Begin("project = SUP"); }), Is(NO_CLOCK));
		CHECK(source.Paths() == std::vector<string> {MYSELF});
	}
}

TEST_CASE("the date is that of the answer that was read, not of one that failed", "[sync_source][begin][clock]") {
	Source source;
	source.Fault(MYSELF, R"("status": 503, "headers": {"Date": "Tue, 05 Jan 2027 09:30:45 GMT", "Retry-After": "0"})");
	const auto before = LocalMicros();
	source.Begin();
	CHECK(source.Count(MYSELF) == 2);
	CHECK(source.start.server_time >= before - 2000000);
	CHECK(source.start.server_time <= LocalMicros() + 2000000);
}

TEST_CASE("a query that Jira cannot read ends the run", "[sync_source][begin]") {
	Source source;
	CHECK_THAT(
	    source.ErrorOf([&] { source.Begin("prority = High"); }),
	    Is("jira_sync: Jira cannot read this JQL: Field 'prority' does not exist or you do not have permission to "
		   "view it. A search would give a wrong result, without an error"));
}

TEST_CASE("a run does not begin without its user", "[sync_source][begin][login]") {
	Source source;
	source.Fault(MYSELF, R"("headers": {"X-AACCOUNTID": "712020:a0000002"})");
	CHECK_THAT(source.ErrorOf([&] { source.Begin(); }), Is(ANOTHER_USER));
	source.Fault(MYSELF, R"("revoke": true)");
	CHECK_THAT(source.ErrorOf([&] { source.Begin(); }), StartsWith("Jira 401 on GET /rest/api/3/myself"));
}

// ------------------------------------------------------------------ the listing

TEST_CASE("all ids come, page by page, within PROJECTS and the query", "[sync_source][list]") {
	Source source;
	source.Begin();
	const auto all = source.List();
	const auto support = source.List("", Source::Support());
	CHECK(all.size() > support.size());
	CHECK(support.size() == 40);
	source.Post("config", R"({"max_id_page": 7})");
	source.Forget();
	CHECK(source.List() == all);
	CHECK(source.Count(SEARCH) == (all.size() + 6) / 7);
	CHECK(source.List("", Source::Support()) == support);
	// OR in the query does not reach over PROJECTS
	const auto either = source.List("project = DEV OR project = SUP", Source::Support());
	CHECK(either == support);
	CHECK(source.List("project = SUP AND project = DEV").empty());
}

TEST_CASE("a listing that is not complete is an error", "[sync_source][list][login]") {
	Source source;
	source.Begin();
	source.Post("config", R"({"max_id_page": 10})");
	const auto error = [&](const string &fault) {
		source.Fault(SEARCH, fault);
		return source.ErrorOf([&] { source.List(); });
	};
	CHECK_THAT(error(R"("skip": 1, "cut": 40)"), ContainsSubstring("the answer is not valid JSON"));
	CHECK_THAT(error(R"("skip": 1, "set": {"nextPageToken": null})"), StartsWith("Jira's search"));
	CHECK_THAT(error(R"("skip": 1, "set": {"issues": null})"), Is("Jira's search: the answer has no list 'issues'"));
	CHECK_THAT(error(R"("skip": 1, "headers": {"X-AACCOUNTID": "712020:a0000002"})"), Is(ANOTHER_USER));
	CHECK_THAT(error(R"("skip": 1, "headers": {"X-AACCOUNTID": ""})"), Is(WithoutUser("POST " + string(SEARCH))));
	CHECK_THAT(error(R"("skip": 1, "status": 400, "message": "The token expired")"),
	           ContainsSubstring("The token expired"));
	// last, as the login is gone then; nobody has no page token
	CHECK_THAT(error(R"("skip": 1, "revoke": true)"),
	           StartsWith("Jira 400 on POST /rest/api/3/search/jql: ") &&
	               ContainsSubstring(" The site rejected the login of secret 'j'."));
}

// ------------------------------------------------------------------ the two proofs

TEST_CASE("an issue that no search lists is found by the reconciled one", "[sync_source][proof]") {
	Source source;
	source.Begin();
	const auto id = source.IdOf("SUP-1"), other = source.IdOf("SUP-2"), dev = source.IdOf("DEV-1");
	source.Change(R"({"unlist": ["SUP-1"]})");
	CHECK_FALSE(Has(source.List(), id));
	CHECK(source.Find({id}) == IdsFound {id});
	CHECK(source.Find({id, other, dev}, "project = SUP") == IdsFound {id, other});
	CHECK(source.Find({id, other, dev}, "project = SUP OR project = DEV", Source::Support()) == IdsFound {id, other});
	const auto fetched = source.Fetch({id});
	REQUIRE(fetched.size() == 1);
	CHECK(fetched.at(id).project_id == SUP);
	CHECK(fetched.at(id).project_key == "SUP");
	CHECK_FALSE(fetched.at(id).archived);
	CHECK(source.Judge(id) == Fate::KEEP);
	CHECK(source.Judge(id, "project = SUP", Source::Support()) == Fate::KEEP);
}

TEST_CASE("the reconciled search knows the present state, though the index is behind", "[sync_source][proof]") {
	Source source;
	source.Begin();
	const auto in = source.IdOf("SUP-2"), out = source.IdOf("SUP-3"), gone = source.IdOf("SUP-5");
	source.Change(R"({"edit": "SUP-3", "fields": {"labels": ["mirror"]}})");
	source.Change(R"({"freeze_index": true})");
	source.Change(R"([{"edit": "SUP-2", "fields": {"labels": ["mirror"]}},
	                  {"edit": "SUP-3", "fields": {"labels": []}}, {"delete": "SUP-5"}])");
	const string query = "labels = mirror";
	CHECK(source.List(query) == Ids {out});
	CHECK(source.Find({in, out, gone}, query) == IdsFound {in});
	CHECK(Has(source.List("project = SUP"), gone));
	CHECK(source.Judge(in, query) == Fate::KEEP);
	CHECK(source.Judge(out, query) == Fate::LEFT);
	CHECK(source.Judge(gone, "project = SUP") == Fate::DELETED);
}

TEST_CASE("an issue that is missing in one proof only is not gone", "[sync_source][proof]") {
	Source source;
	source.Begin();
	const auto id = source.IdOf("SUP-2");
	const auto omit = R"("times": 99, "omit": [")" + id + "\"]";
	source.Fault(FETCH, omit);
	CHECK(source.Fetch({id}).empty());
	CHECK(source.Judge(id) == Fate::CONTRADICTION);
	CHECK(source.Judge(id, "project = SUP") == Fate::CONTRADICTION);
	// the other way round
	source.Fault(SEARCH, R"("times": 99, "set": {"issues": [], "isLast": true})");
	CHECK(source.Find({id}).empty());
	CHECK(source.Judge(id) == Fate::CONTRADICTION);
	CHECK(source.Judge(id, "project = SUP") == Fate::LEFT); // S7 asks CheckJql before it believes this
	source.Post("faults", "[]");
	source.Change(R"({"delete": "SUP-2"})");
	CHECK(source.Judge(id) == Fate::DELETED);
}

TEST_CASE("an issue in issueErrors is not gone", "[sync_source][proof]") {
	Source source;
	source.Begin();
	const auto id = source.IdOf("SUP-2"), other = source.IdOf("SUP-3");
	const string failing = R"("message": "busy", "issue_errors": [")" + id + "\"]";
	source.Fault(FETCH, failing);
	CHECK(source.Fetch({id, other}).size() == 2); // asked for again
	source.Fault(FETCH, R"("times": 99, )" + failing);
	CHECK_THAT(source.ErrorOf([&] { source.Fetch({id, other}); }),
	           StartsWith("Jira could not deliver issue " + id + ", although asked several times: busy."));
	// first it could not be delivered, then it is not mentioned
	source.Post("faults", R"([{"path": ")" + string(FETCH) + "\", " + failing + R"(},
	                          {"path": ")" +
	                          FETCH + R"(", "times": 99, "omit": [")" + id + R"("]}])");
	CHECK_THAT(
	    source.ErrorOf([&] { source.Fetch({id, other}); }),
	    Is("Jira could not deliver issue " + id + ", and then left it out without a word. Run the statement again"));
}

TEST_CASE("a proof that is not complete or not the user's is an error", "[sync_source][proof][login]") {
	Source source;
	source.Begin();
	const auto id = source.IdOf("SUP-2");
	const std::vector<std::pair<string, std::function<void()>>> proofs = {{FETCH, [&] { source.Fetch({id}); }},
	                                                                      {SEARCH, [&] { source.Find({id}); }}};
	for (auto &proof : proofs) {
		const auto error = [&](const string &fault) {
			source.Fault(proof.first, fault);
			return source.ErrorOf(proof.second);
		};
		INFO(proof.first);
		CHECK(source.ErrorOf(proof.second) == "no error");
		CHECK_THAT(error(R"("cut": 15)"), ContainsSubstring("the answer is not valid JSON"));
		CHECK_THAT(error(R"("set": {"issues": null})"), ContainsSubstring("the answer has no list 'issues'"));
		// with nothing in it, as Jira answers somebody who may not see the issue
		CHECK_THAT(error(R"("set": {"issues": []}, "headers": {"X-AACCOUNTID": "712020:a0000002"})"), Is(ANOTHER_USER));
		CHECK_THAT(error(R"("set": {"issues": []}, "headers": {"X-AACCOUNTID": ""})"),
		           Is(WithoutUser("POST " + proof.first)));
		CHECK_THAT(error(R"("status": 403, "message": "No")"), StartsWith("Jira 403 on POST " + proof.first));
	}
	CHECK_THAT(source.ErrorOf([&] {
		source.Fault(FETCH, R"("set": {"issueErrors": null})");
		source.Fetch({id});
	}),
	           Is("Jira's issue/bulkfetch: the answer has no list 'issueErrors'"));
	CHECK_THAT(source.ErrorOf([&] {
		source.Fault(FETCH, R"("set": {"issues": [{"id": ")" + id + R"(", "key": "SUP-2", "fields": {}}]})");
		source.Fetch({id});
	}),
	           Is("Jira's issue/bulkfetch: issue " + id + " came without its project"));
}

TEST_CASE("a login that is revoked between two blocks", "[sync_source][proof][login]") {
	for (auto path : {FETCH, SEARCH}) {
		INFO(path);
		Source source;
		source.Begin();
		source.Fault(path, R"("skip": 1, "revoke": true)");
		const auto ids = Invented(path == FETCH ? 1001 : 51);
		CHECK_THAT(source.ErrorOf([&] { path == FETCH ? void(source.Fetch(ids)) : void(source.Find(ids)); }),
		           Is(AS_NOBODY));
		CHECK(source.Count(path) == 2);
	}
}

TEST_CASE("5001 ids go in blocks within Jira's limits", "[sync_source][proof][limits]") {
	Source source;
	source.Begin();
	auto ids = Invented(4998);
	const auto a = source.IdOf("SUP-1"), b = source.IdOf("DEV-2"), c = source.IdOf("SUP-3");
	ids.insert(ids.begin(), a);
	ids.insert(ids.begin() + 2500, b);
	ids.push_back(c);
	REQUIRE(ids.size() == 5001);
	auto twice = ids;
	twice.push_back(a); // asked for once
	source.Forget();
	const auto fetched = source.Fetch(twice);
	CHECK(fetched.size() == 3);
	CHECK(fetched.at(b).project_id == DEV);
	CHECK(source.Find(twice) == IdsFound {a, b, c});
	size_t fetches = 0, finds = 0, asked = 0, reconciled = 0;
	for (auto &request : source.Log()) {
		CHECK(request.ids <= 1000);
		CHECK(request.reconcile <= 50);
		fetches += request.path == FETCH;
		finds += request.path == SEARCH;
		asked += request.ids;
		reconciled += request.reconcile;
	}
	CHECK(fetches == 6);
	CHECK(finds == 101);
	CHECK(asked == 5001);
	CHECK(reconciled == 5001);
}

TEST_CASE("no ids, no request; and what is no id is not reported as gone", "[sync_source][proof]") {
	Source source;
	source.Begin();
	source.Forget();
	CHECK(source.Fetch({}).empty());
	CHECK(source.Find({}).empty());
	for (auto id : {"SUP-2", "", "010007", "1) OR (id > 0"}) {
		const auto text = "jira_sync: '" + string(id) + "' is not the id of an issue";
		CHECK_THAT(source.ErrorOf([&] { source.Fetch({"10007", id}); }), Is(text));
		CHECK_THAT(source.ErrorOf([&] { source.Find({"10007", id}); }), Is(text));
	}
	CHECK(source.Log().empty());
}

// ------------------------------------------------------------------ projects

TEST_CASE("archived, hidden and deleted", "[sync_source][projects]") {
	Source source;
	source.Begin();
	auto projects = source.Projects();
	REQUIRE(projects.size() == 4);
	CHECK(projects.at(SUP).key == "SUP");
	CHECK_FALSE(projects.at(SUP).archived);
	CHECK(projects.at(OLD).archived);
	const auto sup = source.IdOf("SUP-1"), dev = source.IdOf("DEV-1"), hr = source.IdOf("HR-1");
	const auto single = source.IdOf("DEV-2");

	source.Change(R"([{"archive_project": "SUP"}, {"archive_issue": "DEV-2"}])");
	projects = source.Projects();
	CHECK(projects.at(SUP).archived);
	auto fetched = source.Fetch({sup, dev, single});
	CHECK(fetched.size() == 3);
	CHECK_FALSE(fetched.at(sup).archived); // its project is
	CHECK_FALSE(fetched.at(dev).archived);
	CHECK(fetched.at(single).archived);
	CHECK(source.Find({sup, dev, single}) == IdsFound {dev});
	CHECK(source.Judge(sup) == Fate::ARCHIVED);
	CHECK(source.Judge(single) == Fate::ARCHIVED);

	// a project that the user may only administer is hidden too, though Jira lists it without action=browse
	source.Change(R"([{"hide_projects": ["HR"]}, {"administer_only": ["DEV"]}])");
	projects = source.Projects();
	CHECK(projects.size() == 2);
	CHECK(projects.count(HR) + projects.count(DEV) == 0);
	CHECK(source.Fetch({dev, hr}).empty());
	CHECK(source.Find({dev, hr}).empty());

	source.Change(R"([{"hide_projects": []}, {"administer_only": []}, {"delete": "HR-1"}, {"delete_project": "HR"}])");
	projects = source.Projects();
	CHECK(projects.count(DEV) == 1);
	CHECK(projects.count(HR) == 0);
	CHECK(source.Judge(hr) == Fate::DELETED);
}

TEST_CASE("one hidden issue in a project that is there looks deleted", "[sync_source][projects]") {
	Source source;
	source.Begin();
	const auto id = source.IdOf("SUP-2");
	source.Change(R"({"hide_issues": ["SUP-2"]})");
	CHECK(source.Judge(id) == Fate::DELETED); // Jira does not tell; the limit of CheckLosses is for this
	CHECK(source.Projects().count(SUP) == 1);
}

TEST_CASE("the list of projects is complete or an error", "[sync_source][projects][login]") {
	Source source;
	source.Begin();
	source.Change(R"({"add_projects": 220})");
	CHECK(source.Projects().size() == 224);
	const auto error = [&](const string &fault) {
		source.Fault(PROJECTS, fault);
		return source.ErrorOf([&] { source.Projects(); });
	};
	CHECK_THAT(error(R"("skip": 1, "cut": 40)"), ContainsSubstring("without a list"));
	CHECK_THAT(error(R"("skip": 1, "headers": {"X-AACCOUNTID": "712020:a0000002"})"), Is(ANOTHER_USER));
	CHECK_THAT(error(R"("skip": 1, "set": {"values": []}, "headers": {"X-AACCOUNTID": ""})"),
	           Is(WithoutUser("GET " + string(PROJECTS))));
	CHECK_THAT(error(R"("set": {"values": [{"id": "10000"}]})"),
	           Is("Jira answered GET /rest/api/3/project/search with a project without a key or an id"));
	CHECK_THAT(error(R"("skip": 1, "do": {"delete_project": "DEV"})"),
	           StartsWith("Rows were removed from GET /rest/api/3/project/search while it was read"));
	CHECK_THAT(error(R"("skip": 1, "revoke": true)"), Is(AS_NOBODY));
}

// ------------------------------------------------------------------ a proxy without the header; cancelling; retries

TEST_CASE("if no answer names the user, /myself has the last word", "[sync_source][login]") {
	Source source;
	const string bare = R"([{"path": "/rest/", "times": 999, "headers": {"X-AACCOUNTID": ""}}])";
	source.Post("faults", bare);
	source.Begin();
	CHECK_FALSE(source.start.names_user);
	const auto id = source.IdOf("SUP-2");
	struct Question {
		std::function<size_t()> ask;
		size_t found;
	};
	const auto all = source.List().size();
	const std::vector<Question> questions = {{[&] { return source.List().size(); }, all},
	                                         {[&] { return source.Fetch({id}).size(); }, 1},
	                                         {[&] { return source.Find({id}).size(); }, 1},
	                                         {[&] { return source.Projects().size(); }, 4}};
	for (auto &question : questions) {
		source.Forget();
		CHECK(question.ask() == question.found);
		CHECK(source.Paths().back() == MYSELF);
	}
	// /myself is somebody else now, as if a proxy kept answers
	for (auto &question : questions) {
		source.Post("faults",
		            R"([{"path": "/rest/api/3/myself", "set": {"accountId": "712020:a0000002"}},)" + bare.substr(1));
		CHECK_THAT(source.ErrorOf([&] { question.ask(); }), Is(ANOTHER_USER));
	}
}

TEST_CASE("the user of a run is the one who began it", "[sync_source][login]") {
	Source source;
	source.Begin();
	// another statement learns that the login is somebody else's now, and so do all answers from then on
	source.Fault(MYSELF, R"("set": {"accountId": "712020:a0000002"})");
	source.In([&](ClientContext &context) { source.start.site->Me(context, true); });
	const auto id = source.IdOf("SUP-2");
	source.Post("faults", R"([{"path": "/rest/", "times": 99, "headers": {"X-AACCOUNTID": "712020:a0000002"}}])");
	CHECK_THAT(source.ErrorOf([&] { source.List(); }), Is(ANOTHER_USER));
	CHECK_THAT(source.ErrorOf([&] { source.Fetch({id}); }), Is(ANOTHER_USER));
	CHECK_THAT(source.ErrorOf([&] { source.Find({id}); }), Is(ANOTHER_USER));
	CHECK_THAT(source.ErrorOf([&] { source.Projects(); }), Is(ANOTHER_USER));
}

TEST_CASE("an interrupt ends each of them in the middle", "[sync_source][cancel]") {
	const std::vector<std::pair<string, std::function<void(Source &)>>> questions = {
	    {MYSELF, [](Source &source) { source.Begin(); }},
	    {SEARCH, [](Source &source) { source.List(); }},
	    {SEARCH, [](Source &source) { source.Find(Invented(500)); }},
	    {FETCH, [](Source &source) { source.Fetch(Invented(5000)); }},
	    {PROJECTS, [](Source &source) { source.Projects(); }}};
	for (auto &question : questions) {
		INFO(question.first);
		Source source;
		source.Begin();
		source.Post("config", R"({"max_id_page": 10})");
		source.Forget();
		const bool first = question.first == MYSELF;
		source.Fault(question.first, string(first ? "" : R"("skip": 1, )") + R"("delay_ms": 4000)");
		const auto began = std::chrono::steady_clock::now();
		std::thread ctrl_c([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(1000));
			source.con.Interrupt();
		});
		auto type = ExceptionType::INVALID;
		try {
			question.second(source);
		} catch (std::exception &e) {
			type = ErrorData(e).Type();
		}
		const std::chrono::duration<double> took = std::chrono::steady_clock::now() - began;
		ctrl_c.join();
		CHECK(type == ExceptionType::INTERRUPT);
		CHECK(took.count() < 3);
		std::this_thread::sleep_for(std::chrono::milliseconds(3500)); // the mock is done with it
		CHECK(source.Paths().size() == (first ? 1 : 2));
	}
}

TEST_CASE("what failed on its way is asked again, and nothing but reads is sent", "[sync_source][retry]") {
	Source source;
	const auto id = source.IdOf("SUP-2");
	source.Forget();
	string faults;
	for (auto path : {MYSELF, FIELDS, PARSE, SEARCH, FETCH, PROJECTS}) {
		faults += string(faults.empty() ? "[" : ", ") + R"({"path": ")" + path + R"(", "drop": "after"}, {"path": ")" +
		          path + R"(", "status": 503, "headers": {"Retry-After": "0"}})";
	}
	source.Post("faults", faults + "]");
	source.Begin("project = SUP");
	CHECK(source.List("project = SUP").size() == 40);
	CHECK(source.Fetch({id}).size() == 1);
	CHECK(source.Find({id}).size() == 1);
	CHECK(source.Projects().size() == 4);
	for (auto path : {MYSELF, FIELDS, PARSE, SEARCH, FETCH, PROJECTS}) {
		INFO(path);
		CHECK(source.Count(path) >= 3);
	}
	const std::set<string> reads = {"GET " + string(MYSELF),  "GET " + string(FIELDS), "POST " + string(PARSE),
	                                "POST " + string(SEARCH), "POST " + string(FETCH), "GET " + string(PROJECTS)};
	for (auto &asked : source.Log()) {
		CHECK(reads.count(asked.method + " " + asked.path) == 1);
	}
}
