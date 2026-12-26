// The lists of names and /jql/parse (jira_names.hpp). SQL cannot ask for them until filters are translated, so this
// does, against the mock: test/duckdb/run.sh.
#include "jira_names.hpp"
#include "jira_register.hpp"
#include "jira_site.hpp"

#include "duckdb/main/extension/extension_loader.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <atomic>
#include <cstdlib>
#include <thread>

namespace duckdb {
namespace jira {
extern std::atomic<int64_t> names_seconds_ahead; // jira_names.cpp
extern std::atomic<size_t> names_verdicts_kept;
} // namespace jira
} // namespace duckdb

using namespace duckdb;
using namespace duckdb::jira;
using Catch::Matchers::ContainsSubstring;

namespace {

using Ids = std::vector<std::string>;
using Verdicts = duckdb::vector<bool>;

constexpr const char *STATUS = "/rest/api/3/status";
constexpr const char *TYPES = "/rest/api/3/issuetype";
constexpr const char *PRIORITIES = "/rest/api/3/priority/search";
constexpr const char *RESOLUTIONS = "/rest/api/3/resolution/search";
constexpr const char *PROJECTS = "/rest/api/3/project/search";
constexpr const char *PARSE = "/rest/api/3/jql/parse";
constexpr const char *MYSELF = "/rest/api/3/myself";
constexpr const char *FIELDS = "/rest/api/3/field";

struct Mock {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	explicit Mock(const string &email = "admin@example.com", const string &token = "mock-token")
	    : db(nullptr, Config()), con(db) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterPing(loader);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SELECT jira_mock('POST', '/__mock/reset')");
		const auto url = std::getenv("JIRA_MOCK_URL");
		Do("CREATE SECRET j (TYPE jira, SITE '" + string(url ? url : "") + "', EMAIL '" + email + "', API_TOKEN '" +
		   token + "')");
	}
	string Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		for (auto &row : *result) {
			return row.template GetValue<string>(0);
		}
		return "";
	}
	void Post(const string &control, const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/" + control + "', '" + json + "')");
	}
	string Log() {
		return Do("SELECT jira_mock('GET', '/__mock/requests')");
	}
	static int Count(const string &text, const string &part) {
		int n = 0;
		for (auto at = text.find(part); at != string::npos; at = text.find(part, at + part.size())) {
			n++;
		}
		return n;
	}
	//! How many requests the mock got for this path.
	int Asked(const string &path) {
		return Count(Log(), "\"" + path + "\"");
	}
};

Pred On(const string &field, const std::vector<std::string> &values, FieldPart part = FieldPart::NAME,
        PredOp op = PredOp::EQ) {
	Pred pred;
	pred.op = op;
	pred.field_id = field;
	pred.part = part;
	pred.values = values;
	return pred;
}

Pred Of(PredOp op, const std::vector<Pred> &children) {
	Pred pred;
	pred.op = op;
	pred.children = children;
	return pred;
}

const duckdb::vector<Pred> EVERY_NAME {On("status", {"Done"}), On("issuetype", {"Bug"}), On("priority", {"High"}),
                                       On("resolution", {"Done"})};

SiteFacts Facts(Connection &con, const duckdb::vector<Pred> &filters) {
	SiteFacts facts;
	con.context->RunFunctionInTransaction([&] {
		const auto site = SiteOf(*con.context, "j");
		facts = site->Names().Facts(*con.context, *site, filters);
	});
	return facts;
}

Verdicts Check(Connection &con, const duckdb::vector<string> &terms) {
	Verdicts verdicts;
	con.context->RunFunctionInTransaction([&] {
		const auto site = SiteOf(*con.context, "j");
		verdicts = site->Names().Check(*con.context, *site, terms);
	});
	return verdicts;
}

void Clear(Connection &con) {
	con.context->RunFunctionInTransaction([&] { SiteOf(*con.context, "j")->Names().Clear(); });
}

//! The ids that show the name; {"none"} if the name must not be sent.
Ids IdsOf(const SiteFacts &facts, const string &field, const string &name) {
	std::vector<std::string> ids;
	return facts.ids_of && facts.ids_of(field, name, ids) ? ids : Ids {"none"};
}

string ProjectId(const SiteFacts &facts, const string &key) {
	std::string id;
	return facts.project_id && facts.project_id(key, id) ? id : "none";
}

//! The error of one call, or "no error".
string ErrorOf(const std::function<void()> &what) {
	try {
		what();
	} catch (std::exception &e) {
		return ErrorData(e).RawMessage();
	}
	return "no error";
}

//! The same from `n` connections at once.
std::vector<string> AtOnce(Mock &mock, int n, const std::function<string(Connection &)> &what) {
	std::vector<string> results(n);
	std::vector<std::thread> threads;
	for (int t = 0; t < n; t++) {
		threads.emplace_back([&, t] {
			Connection con(mock.db);
			results[t] = what(con);
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	return results;
}

void Wait(int milliseconds) {
	std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

//! The clock of the tests is right again before every run of a test, whatever ran before: newer Catch2 shuffles them.
struct RightClock : Catch::EventListenerBase {
	using EventListenerBase::EventListenerBase;
	void testCasePartialStarting(const Catch::TestCaseInfo &, uint64_t) override {
		names_seconds_ahead = 0;
	}
};
CATCH_REGISTER_LISTENER(RightClock)

} // namespace

TEST_CASE("a name becomes all ids that show it", "[names]") {
	Mock mock;
	mock.Post("change", R"({"add_status": "Done", "category": "done"})"); // of another team, say
	const auto facts = Facts(mock.con, EVERY_NAME);
	const auto done = IdsOf(facts, "status", "Done");
	REQUIRE(done.size() == 2);
	CHECK(done[0] == "10012");
	CHECK(done[1] != "10012");
	CHECK(IdsOf(facts, "status", "To Do") == Ids {"10010"});
	CHECK(IdsOf(facts, "priority", "High") == Ids {"2"});
	CHECK(IdsOf(facts, "resolution", "Done") == Ids {"10000"});
	CHECK(IdsOf(facts, "issuetype", "Bug").size() == 1);
	// DuckDB compares exactly, so a name in another spelling keeps no row
	CHECK(IdsOf(facts, "status", "done") == Ids {"none"});
	CHECK(IdsOf(facts, "status", "Nope") == Ids {"none"});
	CHECK(IdsOf(facts, "assignee", "Done") == Ids {"none"});
	// what was measured, and what was not (M-4, M-16)
	CHECK(facts.empty_resolution);
	CHECK_FALSE(facts.open_sprints);
	CHECK_FALSE(facts.past_sprints);
}

TEST_CASE("only the lists that the filters need are read", "[names]") {
	Mock mock;
	// categories and project ids are sent as they are, the other comparisons not at all
	Facts(mock.con,
	      {On("status", {"done"}, FieldPart::CATEGORY), On("status", {"Done"}, FieldPart::NAME, PredOp::NOT_IN),
	       On("project", {"10000"}, FieldPart::ID), On("labels", {"leak"}, FieldPart::VALUE, PredOp::HAS_ELEMENT)});
	CHECK(Mock::Count(mock.Log(), "\"method\"") == 0); // not even /myself

	const auto facts =
	    Facts(mock.con, {Of(PredOp::OR, {Of(PredOp::AND, {On("priority", {"High"})}),
		                                 On("status", {"Done", "To Do"}, FieldPart::NAME, PredOp::IN)})});
	CHECK(IdsOf(facts, "priority", "High") == Ids {"2"});
	CHECK(IdsOf(facts, "resolution", "Done") == Ids {"none"});
	CHECK(mock.Asked(MYSELF) == 1);
	CHECK(mock.Asked(STATUS) == 1);
	CHECK(mock.Asked(PRIORITIES) == 2); // a list of pages ends at an empty one
	CHECK(mock.Asked(TYPES) == 0);
	CHECK(mock.Asked(RESOLUTIONS) == 0);
	CHECK(mock.Asked(PROJECTS) == 0);
}

TEST_CASE("a filter on an id needs the list too: JQL could read the id as a name", "[names]") {
	Mock mock;
	mock.Post("faults", R"([{"path": "/rest/api/3/priority/search",
	    "set": {"values": [{"id": "4", "name": "Low"}, {"id": "9", "name": "4"}]}}])");
	// only the first page is replaced: the pages after it are the mock's own
	const auto facts = Facts(mock.con, {On("priority", {"4"}, FieldPart::ID)});
	CHECK(IdsOf(facts, "priority", "4") == Ids {"9"});
	CHECK(mock.Asked(STATUS) == 0);
}

TEST_CASE("an empty list makes the names of all of them unknown", "[names]") {
	Mock mock;
	mock.Post("faults", R"([{"path": "/rest/api/3/priority/search", "set": {"values": []}}])");
	// 2A takes "no entry has this name" for an answer, which an empty list cannot give
	const auto facts = Facts(mock.con, {On("status", {"Done"}), On("priority", {"4"}, FieldPart::ID)});
	CHECK_FALSE(facts.ids_of);
}

TEST_CASE("a list is read again when it is 60 seconds old, or forgotten", "[names]") {
	Mock mock;
	const duckdb::vector<Pred> status {On("status", {"Done"})};
	CHECK(IdsOf(Facts(mock.con, status), "status", "Done") == Ids {"10012"});
	mock.Post("change", R"({"add_status": "Done", "category": "done"})");
	names_seconds_ahead = 59;
	CHECK(IdsOf(Facts(mock.con, status), "status", "Done") == Ids {"10012"});
	CHECK(mock.Asked(STATUS) == 1);
	names_seconds_ahead = 61;
	CHECK(IdsOf(Facts(mock.con, status), "status", "Done").size() == 2);
	CHECK(mock.Asked(STATUS) == 2);

	mock.Post("change", R"({"add_status": "Done", "category": "done"})");
	Clear(mock.con);
	CHECK(IdsOf(Facts(mock.con, status), "status", "Done").size() == 3);
	CHECK(mock.Asked(STATUS) == 3);
}

TEST_CASE("names are not sent for a user whose language is not English", "[names]") {
	Mock mock;
	mock.Post("config", R"({"locale": "de_DE"})");
	// a team's own status is named like Jira's "Done" in German
	mock.Post("change", R"({"add_status": "Fertig", "category": "done"})");
	const auto facts = Facts(
	    mock.con, {On("status", {"Fertig"}), On("resolution", {"Fertig"}), On("project", {"SUP"}, FieldPart::KEY)});
	CHECK(IdsOf(facts, "status", "Fertig") == Ids {"none"});
	CHECK(IdsOf(facts, "resolution", "Fertig") == Ids {"none"});
	CHECK(mock.Asked(STATUS) == 0);
	CHECK(mock.Asked(RESOLUTIONS) == 0);
	CHECK(ProjectId(facts, "SUP") == "10001"); // keys are not translated
}

TEST_CASE("project keys become ids", "[names]") {
	Mock mock("agent@example.com", "agent-token"); // may not see HR
	mock.Post("config", R"({"max_list_page": 1})");
	const duckdb::vector<Pred> filters {On("project", {"DEV", "HR"}, FieldPart::KEY, PredOp::IN)};
	const auto facts = Facts(mock.con, filters);
	CHECK(ProjectId(facts, "DEV") == "10000");
	CHECK(ProjectId(facts, "SUP") == "10001");
	CHECK(ProjectId(facts, "HR") == "none");
	CHECK(mock.Asked(PROJECTS) == 3);                          // short pages, then an empty one
	Facts(mock.con, {On("project", {"DEV"}, FieldPart::KEY)}); // a known key asks nothing
	CHECK(mock.Asked(PROJECTS) == 3);

	// no project at all: nothing is known, so no scan is called empty
	Clear(mock.con);
	mock.Post("faults", R"([{"path": "/rest/api/3/project/search", "set": {"values": []}}])");
	CHECK_FALSE(Facts(mock.con, filters).project_id);
}

TEST_CASE("a project created since the list was read is found", "[names]") {
	Mock mock;
	Facts(mock.con, {On("project", {"DEV"}, FieldPart::KEY)});
	const auto asked = mock.Asked(PROJECTS);
	mock.Post("change", R"({"add_projects": ["NEW"]})");
	// beside a known one, as in IN
	const auto facts = Facts(mock.con, {On("project", {"DEV", "NEW"}, FieldPart::KEY, PredOp::IN)});
	CHECK(ProjectId(facts, "DEV") == "10000");
	CHECK(ProjectId(facts, "NEW") != "none");
	CHECK(mock.Asked(PROJECTS) == 2 * asked); // one more reading
	Facts(mock.con, {On("project", {"NEW"}, FieldPart::KEY)});
	CHECK(mock.Asked(PROJECTS) == 2 * asked);
}

TEST_CASE("a key that no project has costs one reading of the list per call", "[names]") {
	Mock mock;
	const duckdb::vector<Pred> unknown {Of(PredOp::OR, {On("project", {"NOPE"}, FieldPart::KEY),
	                                                    On("project", {"GONE", "SUP"}, FieldPart::KEY, PredOp::IN)})};
	// a call that reads the list does not read it twice
	CHECK(ProjectId(Facts(mock.con, unknown), "NOPE") == "none");
	const auto reading = mock.Asked(PROJECTS);
	CHECK(reading == 2); // one page and the empty one
	for (int statement = 2; statement <= 3; statement++) {
		CHECK(ProjectId(Facts(mock.con, unknown), "NOPE") == "none");
		CHECK(mock.Asked(PROJECTS) == statement * reading);
	}

	// statements at once share it
	mock.Post("faults", R"([{"path": "/rest/api/3/project/search", "delay_ms": 700}])");
	for (auto &result : AtOnce(mock, 8, [&](Connection &con) { return ProjectId(Facts(con, unknown), "SUP"); })) {
		CHECK(result == "10001");
	}
	// one for all, or a second one for those that began after it had
	CHECK(mock.Asked(PROJECTS) <= 5 * reading);
}

TEST_CASE("a reading that began before a call does not answer for an unknown key", "[names]") {
	Mock mock;
	mock.Post("faults",
	          R"([{"path": "/rest/api/3/project/search", "delay_ms": 700, "skip": 1, "set": {"values": []}}])");
	const duckdb::vector<Pred> later {On("project", {"ZNEW"}, FieldPart::KEY)};
	Connection first(mock.db);
	// the first page is read before ZNEW exists (it sorts last, so no entry moves to the next page), the empty one
	// after it is slow
	string error;
	std::thread one([&] { error = ErrorOf([&] { Facts(first, later); }); });
	Wait(300);
	mock.Post("change", R"({"add_projects": ["ZNEW"]})");
	const auto facts = Facts(mock.con, later);
	one.join();
	CHECK(error == "no error");
	CHECK(ProjectId(facts, "ZNEW") != "none");
}

TEST_CASE("the names of users are not sent, also without the right to browse users", "[names]") {
	Mock mock;
	mock.Post("config", R"({"browse_users": false})");
	const auto facts = Facts(mock.con, {On("assignee", {"Mara Lindqvist"})});
	CHECK(IdsOf(facts, "assignee", "Mara Lindqvist") == Ids {"none"});
	CHECK(mock.Asked("/rest/api/3/users/search") == 0);
}

TEST_CASE("a list that failed or is incomplete is an error and is not kept", "[names]") {
	Mock mock;
	const duckdb::vector<Pred> priority {On("priority", {"High"})};
	const auto fails = [&](const string &fault) {
		Clear(mock.con);
		mock.Post("faults", "[" + fault + "]");
		return ErrorOf([&] { Facts(mock.con, priority); });
	};
	const string path = R"("path": "/rest/api/3/priority/search")";
	CHECK_THAT(fails("{" + path + R"(, "skip": 1, "status": 500, "message": "Oops"})"), ContainsSubstring("Oops"));
	CHECK_THAT(fails("{" + path + R"(, "set": {"values": null}})"),
	           ContainsSubstring("GET /rest/api/3/priority/search without a list"));
	CHECK_THAT(fails("{" + path + R"(, "set": {"values": [{"id": "1"}]}})"),
	           ContainsSubstring("an entry without an id or a name"));
	CHECK_THAT(fails("{" + path + R"(, "set": {"values": [{"id": "1", "name": "Highest"}]}, "times": 2})"),
	           ContainsSubstring("the same entries twice"));
	// whoever asks next reads the list himself
	CHECK(IdsOf(Facts(mock.con, priority), "priority", "High") == Ids {"2"});

	Clear(mock.con);
	mock.Post("faults", R"([{"path": "/rest/api/3/status", "revoke": true}])");
	CHECK_THAT(ErrorOf([&] { Facts(mock.con, {On("status", {"Done"})}); }),
	           ContainsSubstring("The site rejected the login of secret 'j'"));
}

TEST_CASE("who asks while a list is read waits for that answer", "[names]") {
	Mock mock;
	Facts(mock.con, {On("priority", {"High"})}); // /myself is known
	const auto ask = [](Connection &con) {
		string result;
		const auto error = ErrorOf([&] { result = IdsOf(Facts(con, {On("status", {"Done"})}), "status", "Done")[0]; });
		return error == "no error" ? result : error;
	};
	mock.Post("faults", R"([{"path": "/rest/api/3/status", "delay_ms": 700, "times": 8}])");
	for (auto &result : AtOnce(mock, 8, ask)) {
		CHECK(result == "10012");
	}
	CHECK(mock.Asked(STATUS) == 1);

	Clear(mock.con);
	mock.Post("faults", R"([{"path": "/rest/api/3/status", "delay_ms": 700, "status": 500, "message": "Oops",
	                         "times": 8}])");
	for (auto &result : AtOnce(mock, 8, ask)) {
		CHECK_THAT(result, ContainsSubstring("Jira 500 on GET /rest/api/3/status: Oops"));
	}
	CHECK(mock.Asked(STATUS) == 2);
}

TEST_CASE("an interrupt ends the waiting for a list, and only for the one interrupted", "[names]") {
	Mock mock;
	const duckdb::vector<Pred> status {On("status", {"Done"})};
	Facts(mock.con, {On("priority", {"High"})});
	for (const bool loader : {false, true}) {
		Clear(mock.con);
		mock.Post("faults", R"([{"path": "/rest/api/3/status", "delay_ms": 1500}])");
		Connection first(mock.db), second(mock.db);
		string first_error, second_error;
		std::thread one([&] { first_error = ErrorOf([&] { Facts(first, status); }); });
		Wait(300);
		std::thread two([&] { second_error = ErrorOf([&] { Facts(second, status); }); });
		Wait(300);
		const auto start = std::chrono::steady_clock::now();
		(loader ? first : second).Interrupt();
		(loader ? one : two).join();
		CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(600));
		(loader ? two : one).join();
		CHECK_THAT(loader ? first_error : second_error, ContainsSubstring("Interrupted"));
		CHECK((loader ? second_error : first_error) == "no error");
	}
	CHECK(mock.Asked(STATUS) == 3); // the one that waited asked again
}

TEST_CASE("equal queries are checked once, for jira_metadata_ttl", "[names]") {
	Mock mock;
	const auto verdicts = Check(mock.con, {"project = DEV", "project = NOPE", "project = DEV"});
	CHECK(verdicts == Verdicts {true, false, true});
	CHECK(Check(mock.con, {"project = NOPE"}) == Verdicts {false});
	CHECK(Check(mock.con, {}).empty());
	CHECK(mock.Asked(PARSE) == 1);
	CHECK(Check(mock.con, {"project = DEV", "project = SUP"}) == Verdicts {true, true});
	CHECK(mock.Asked(PARSE) == 2);
	CHECK(Mock::Count(mock.Log(), "project = DEV") == 1);
	CHECK(mock.Asked(FIELDS) == 0);

	Clear(mock.con);
	Check(mock.con, {"project = DEV"});
	CHECK(mock.Asked(PARSE) == 3);
	mock.Do("SET jira_metadata_ttl = 0");
	Check(mock.con, {"project = DEV"});
	CHECK(mock.Asked(PARSE) == 4);
}

TEST_CASE("verdicts that are too old are dropped when one is stored", "[names]") {
	Mock mock;
	Check(mock.con, {"project = DEV", "project = SUP"});
	CHECK(names_verdicts_kept == 2);
	names_seconds_ahead = 3601;
	Check(mock.con, {"project = HR"});
	CHECK(names_verdicts_kept == 1);
}

TEST_CASE("a verdict that is being asked for is not dropped", "[names]") {
	Mock mock;
	mock.Post("faults", R"([{"path": "/rest/api/3/jql/parse", "delay_ms": 700}])");
	Connection first(mock.db), second(mock.db);
	Verdicts one, two;
	std::thread asking([&] { one = Check(first, {"project = DEV"}); });
	Wait(300);
	Check(mock.con, {"project = SUP"}); // stores, and drops what is old
	two = Check(second, {"project = DEV"});
	asking.join();
	CHECK(one == Verdicts {true});
	CHECK(two == Verdicts {true});
	CHECK(mock.Asked(PARSE) == 2);
}

TEST_CASE("an unknown field reads the fields again", "[names]") {
	Mock mock;
	CHECK(Check(mock.con, {"prority = High"}) == Verdicts {false});
	CHECK(mock.Asked(FIELDS) == 1);
	CHECK(Check(mock.con, {"prority = High"}) == Verdicts {false});
	CHECK(mock.Asked(FIELDS) == 1);
}

TEST_CASE("an answer of /jql/parse that is incomplete or complains", "[names]") {
	Mock mock;
	mock.Post("faults", R"([{"path": "/rest/api/3/jql/parse", "set": {"queries": []}}])");
	CHECK_THAT(ErrorOf([&] { Check(mock.con, {"project = DEV"}); }),
	           ContainsSubstring("POST /rest/api/3/jql/parse without a verdict for each query"));
	CHECK(Check(mock.con, {"project = DEV"}) == Verdicts {true});
	// a warning is a complaint too
	mock.Post("faults", R"([{"path": "/rest/api/3/jql/parse",
	    "set": {"queries": [{"query": "project = SUP", "structure": {}, "warnings": ["careful"]}]}}])");
	CHECK(Check(mock.con, {"project = SUP"}) == Verdicts {false});
}

TEST_CASE("equal queries that are checked at once are asked once", "[names]") {
	Mock mock;
	mock.Post("faults", R"([{"path": "/rest/api/3/jql/parse", "delay_ms": 700, "times": 8}])");
	const auto ask = [](Connection &con) {
		string result;
		const auto error = ErrorOf([&] { result = Check(con, {"project = DEV"})[0] ? "yes" : "no"; });
		return error == "no error" ? result : error;
	};
	for (auto &result : AtOnce(mock, 8, ask)) {
		CHECK(result == "yes");
	}
	CHECK(mock.Asked(PARSE) == 1);
}
