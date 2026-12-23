#include <catch2/catch_test_macros.hpp>

#include "duckdb.hpp"
#include "duckdb/main/extension.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include "jira_decode.hpp"
#include "jira_register.hpp"

#include <thread>

using namespace duckdb;
using namespace duckdb::jira;
using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {
// to be declared in jira_decode.hpp: a change to a header that the coordinator makes
void RecordConversionFailure(ClientContext &context, const string &table, const string &column, const string &id,
                             yyjson_val *value, const LogicalType &type);
} // namespace jira
} // namespace duckdb

namespace {

//! A document as the scan reads it: numbers beyond 64 bits or a double are raw values.
struct Json {
	yyjson_doc *doc;
	explicit Json(const string &text, yyjson_read_flag flags = YYJSON_READ_BIGNUM_AS_RAW) {
		doc = yyjson_read(text.data(), text.size(), flags);
		REQUIRE(doc);
	}
	~Json() {
		yyjson_doc_free(doc);
	}
	yyjson_val *Root() const {
		return yyjson_doc_get_root(doc);
	}
};

//! A value without its types: texts in quotes, structs by position.
string Show(const Value &v) {
	if (v.IsNull()) {
		return "NULL";
	}
	const auto id = v.type().id();
	if (id == LogicalTypeId::STRUCT || id == LogicalTypeId::LIST) {
		auto &children = id == LogicalTypeId::STRUCT ? StructValue::GetChildren(v) : ListValue::GetChildren(v);
		string out;
		for (auto &child : children) {
			out += (out.empty() ? "" : ", ") + Show(child);
		}
		return id == LogicalTypeId::STRUCT ? "{" + out + "}" : "[" + out + "]";
	}
	return id == LogicalTypeId::VARCHAR ? "'" + StringValue::Get(v) + "'" : v.ToString();
}

struct Result {
	bool ok;
	string shown;
};

Result Decode(yyjson_val *value, FieldKind kind, RichText rich = RichText::TEXT) {
	Vector out(TypeOf(kind, rich));
	const bool ok = DecodeField(value, kind, rich, out, 0);
	return {ok, Show(out.GetValue(0))};
}

//! The value a field has with this JSON; it must fit.
string Fits(const string &json, FieldKind kind, RichText rich = RichText::TEXT) {
	Json doc(json);
	auto result = Decode(doc.Root(), kind, rich);
	INFO(json);
	CHECK(result.ok);
	return result.shown;
}

//! It does not fit: NULL and reported.
void DoesNotFit(const string &json, FieldKind kind, RichText rich = RichText::TEXT) {
	Json doc(json);
	auto result = Decode(doc.Root(), kind, rich);
	INFO(json);
	CHECK_FALSE(result.ok);
	CHECK(result.shown == "NULL");
}

string TypeText(FieldKind kind, RichText rich = RichText::TEXT) {
	auto text = TypeOf(kind, rich).ToString();
	text.erase(std::remove(text.begin(), text.end(), '"'), text.end()); // 2.0 quotes some member names
	return text;
}

const std::vector<FieldKind> ALL_KINDS {
    FieldKind::JSON,      FieldKind::TEXT,       FieldKind::RICH_TEXT,  FieldKind::NUMBER,      FieldKind::DATE,
    FieldKind::TIMESTAMP, FieldKind::USER,       FieldKind::NAMED,      FieldKind::OPTION,      FieldKind::PROJECT,
    FieldKind::ISSUE,     FieldKind::TEXT_LIST,  FieldKind::NAMED_LIST, FieldKind::OPTION_LIST, FieldKind::USER_LIST,
    FieldKind::STATUS,    FieldKind::ISSUE_TYPE, FieldKind::SPRINT_LIST};

} // namespace

TEST_CASE("each kind has its column type", "[decode]") {
	CHECK(TypeOf(FieldKind::JSON, RichText::TEXT) == LogicalType::JSON());
	CHECK(TypeOf(FieldKind::TEXT, RichText::ADF) == LogicalType::VARCHAR);
	CHECK(TypeOf(FieldKind::RICH_TEXT, RichText::TEXT) == LogicalType::VARCHAR);
	CHECK(TypeOf(FieldKind::RICH_TEXT, RichText::ADF) == LogicalType::JSON());
	CHECK(TypeOf(FieldKind::NUMBER, RichText::TEXT) == LogicalType::DOUBLE);
	CHECK(TypeOf(FieldKind::DATE, RichText::TEXT) == LogicalType::DATE);
	CHECK(TypeOf(FieldKind::TIMESTAMP, RichText::TEXT) == LogicalType::TIMESTAMP_TZ);
	CHECK(TypeText(FieldKind::USER) == "STRUCT(id VARCHAR, name VARCHAR)");
	CHECK(TypeText(FieldKind::NAMED) == "STRUCT(id VARCHAR, name VARCHAR)");
	CHECK(TypeText(FieldKind::OPTION) == "STRUCT(id VARCHAR, name VARCHAR)");
	CHECK(TypeText(FieldKind::PROJECT) == "STRUCT(id VARCHAR, key VARCHAR, name VARCHAR)");
	CHECK(TypeText(FieldKind::ISSUE) == "STRUCT(id VARCHAR, key VARCHAR)");
	CHECK(TypeText(FieldKind::STATUS) == "STRUCT(id VARCHAR, name VARCHAR, category VARCHAR)");
	CHECK(TypeText(FieldKind::ISSUE_TYPE) == "STRUCT(id VARCHAR, name VARCHAR, level INTEGER)");
	CHECK(TypeText(FieldKind::TEXT_LIST) == "VARCHAR[]");
	CHECK(TypeText(FieldKind::NAMED_LIST) == "STRUCT(id VARCHAR[], name VARCHAR[])");
	CHECK(TypeText(FieldKind::OPTION_LIST) == "STRUCT(id VARCHAR[], name VARCHAR[])");
	CHECK(TypeText(FieldKind::USER_LIST) == "STRUCT(id VARCHAR[], name VARCHAR[])");
	CHECK(TypeText(FieldKind::SPRINT_LIST) == "STRUCT(id VARCHAR[], name VARCHAR[], state VARCHAR[])");
}

TEST_CASE("null and a missing member are no failure: NULL, and lists are empty", "[decode]") {
	const std::map<FieldKind, string> empty {{FieldKind::TEXT_LIST, "[]"},
	                                         {FieldKind::NAMED_LIST, "{[], []}"},
	                                         {FieldKind::OPTION_LIST, "{[], []}"},
	                                         {FieldKind::USER_LIST, "{[], []}"},
	                                         {FieldKind::SPRINT_LIST, "{[], [], []}"}};
	Json null("null");
	for (auto kind : ALL_KINDS) {
		for (auto rich : {RichText::TEXT, RichText::ADF}) {
			const auto expected = empty.count(kind) ? empty.at(kind) : "NULL";
			for (auto value : {null.Root(), static_cast<yyjson_val *>(nullptr)}) {
				auto result = Decode(value, kind, rich);
				INFO(static_cast<int>(kind));
				CHECK(result.ok);
				CHECK(result.shown == expected);
			}
		}
	}
}

TEST_CASE("texts", "[decode]") {
	CHECK(Fits(R"("Seal leaks ü 🚀")", FieldKind::TEXT) == "'Seal leaks ü 🚀'");
	CHECK(Fits(R"("")", FieldKind::TEXT) == "''");
	CHECK(Fits(R"("a\u0000b")", FieldKind::TEXT) == string("'a\0b'", 5));
	for (auto bad : {"1", "true", "[]", "{}", R"(["a"])"}) {
		DoesNotFit(bad, FieldKind::TEXT);
	}
}

TEST_CASE("texts that are no Unicode do not fit", "[decode]") {
	// An escaped lone surrogate never gets here: yyjson refuses the whole document, whatever the flags.
	const auto flags = YYJSON_READ_ALLOW_INVALID_UNICODE;
	for (string escaped : {R"("cut \ud83d")", R"("\udc00 cut")"}) {
		CHECK(yyjson_read(escaped.data(), escaped.size(), flags) == nullptr);
	}
	// bytes that are no UTF-8, a surrogate among them, from a reader that lets them through
	for (auto bad : {"\"\xff\"", "\"\xed\xa0\x80\""}) {
		Json doc(bad, flags);
		for (auto kind : {FieldKind::TEXT, FieldKind::RICH_TEXT, FieldKind::JSON, FieldKind::DATE}) {
			auto result = Decode(doc.Root(), kind);
			INFO(bad);
			CHECK_FALSE(result.ok);
			CHECK(result.shown == "NULL");
		}
	}
	Json user("{\"accountId\": \"a1\", \"displayName\": \"\xff\"}", flags);
	CHECK_FALSE(Decode(user.Root(), FieldKind::USER).ok);
	Json labels("[\"a\", \"\xff\"]", flags);
	CHECK_FALSE(Decode(labels.Root(), FieldKind::TEXT_LIST).ok);
}

TEST_CASE("numbers", "[decode]") {
	CHECK(Fits("5", FieldKind::NUMBER) == "5.0");
	CHECK(Fits("-2.5", FieldKind::NUMBER) == "-2.5");
	CHECK(Fits("0", FieldKind::NUMBER) == "0.0");
	CHECK(Fits("9223372036854775807", FieldKind::NUMBER) == "9.223372036854776e+18"); // BIGINT, as a double
	CHECK(Fits("18446744073709551615", FieldKind::NUMBER) == "1.8446744073709552e+19");
	// beyond 64 bits yyjson hands over the digits
	CHECK(Fits("100000000000000000000000", FieldKind::NUMBER) == "1e+23");
	CHECK(Fits("-100000000000000000000000", FieldKind::NUMBER) == "-1e+23");
	DoesNotFit("1e400", FieldKind::NUMBER);
	DoesNotFit("-1e400", FieldKind::NUMBER);
	for (auto bad : {R"("5")", "true", "[]", "{}"}) {
		DoesNotFit(bad, FieldKind::NUMBER);
	}
}

TEST_CASE("dates", "[decode]") {
	CHECK(Fits(R"("2026-01-05")", FieldKind::DATE) == "2026-01-05");
	CHECK(Fits(R"("1969-12-31")", FieldKind::DATE) == "1969-12-31");
	for (auto bad : {R"("2026-02-30")", R"("2026-01-05T00:00:00Z")", R"("")", R"("soon")", "20260105"}) {
		DoesNotFit(bad, FieldKind::DATE);
	}
}

TEST_CASE("times are instants, whatever offset they are written with", "[decode]") {
	const string instant = "2026-01-05 09:30:45.123+00";
	for (auto text : {R"("2026-01-05T10:30:45.123+0100")", R"("2026-01-05T04:00:45.123-0530")",
	                  R"("2026-01-05T23:30:45.123+14:00")", R"("2026-01-05T09:30:45.123Z")"}) {
		CHECK(Fits(text, FieldKind::TIMESTAMP) == instant);
	}
	CHECK(Fits(R"("1969-12-31T23:30:00.000-0100")", FieldKind::TIMESTAMP) == "1970-01-01 00:30:00+00");
	for (auto bad : {R"("2026-01-05T10:30:45.123")", R"("2026-01-05")", R"("2026-13-05T10:30:45Z")", "1767605445"}) {
		DoesNotFit(bad, FieldKind::TIMESTAMP);
	}
}

TEST_CASE("objects give their members, and only an id is required", "[decode]") {
	CHECK(Fits(R"({"accountId": "557058:ab", "displayName": "Mara", "active": true})", FieldKind::USER) ==
	      "{'557058:ab', 'Mara'}");
	CHECK(Fits(R"({"accountId": "557058:ab"})", FieldKind::USER) == "{'557058:ab', NULL}");
	CHECK(Fits(R"({"accountId": "a1", "displayName": null})", FieldKind::USER) == "{'a1', NULL}");
	CHECK(Fits(R"({"id": "3", "name": "Medium"})", FieldKind::NAMED) == "{'3', 'Medium'}");
	CHECK(Fits(R"({"id": "100301", "value": "Gold", "name": "not this"})", FieldKind::OPTION) == "{'100301', 'Gold'}");
	CHECK(Fits(R"({"id": "10000", "key": "DEV", "name": "Development"})", FieldKind::PROJECT) ==
	      "{'10000', 'DEV', 'Development'}");
	CHECK(Fits(R"({"id": "10042", "key": "DEV-7", "fields": {}})", FieldKind::ISSUE) == "{'10042', 'DEV-7'}");
	for (auto kind : {FieldKind::USER, FieldKind::NAMED, FieldKind::OPTION, FieldKind::PROJECT, FieldKind::ISSUE,
	                  FieldKind::STATUS, FieldKind::ISSUE_TYPE}) {
		for (auto bad : {R"("Mara")", "1", "true", "[]", "{}", R"({"name": "High"})", R"({"id": ""})",
		                 R"({"accountId": ""})", R"({"id": 1.5})", R"({"id": true, "accountId": {}})",
		                 R"({"id": 100000000000000000000000, "accountId": 100000000000000000000000})"}) {
			DoesNotFit(bad, kind);
		}
	}
	// a member of the wrong type: not half an object
	DoesNotFit(R"({"accountId": "a1", "displayName": 5})", FieldKind::USER);
	DoesNotFit(R"({"id": "1", "name": ["x"]})", FieldKind::NAMED);
	DoesNotFit(R"({"id": "1", "key": 2, "name": "Development"})", FieldKind::PROJECT);
}

TEST_CASE("a status with its category, a type with its level", "[decode]") {
	CHECK(Fits(R"({"id": "3", "name": "Done", "statusCategory": {"id": 3, "key": "done", "name": "Fertig"}})",
	           FieldKind::STATUS) == "{'3', 'Done', 'done'}");
	CHECK(Fits(R"({"id": "4", "name": "Odd", "statusCategory": {"id": 1, "key": "undefined"}})", FieldKind::STATUS) ==
	      "{'4', 'Odd', 'undefined'}");
	CHECK(Fits(R"({"id": "4", "name": "Odd"})", FieldKind::STATUS) == "{'4', 'Odd', NULL}");
	CHECK(Fits(R"({"id": "4", "statusCategory": null})", FieldKind::STATUS) == "{'4', NULL, NULL}");
	DoesNotFit(R"({"id": "4", "statusCategory": "done"})", FieldKind::STATUS);
	DoesNotFit(R"({"id": "4", "statusCategory": {"key": 3}})", FieldKind::STATUS);

	CHECK(Fits(R"({"id": "10001", "name": "Epic", "hierarchyLevel": 1})", FieldKind::ISSUE_TYPE) ==
	      "{'10001', 'Epic', 1}");
	CHECK(Fits(R"({"id": "5", "name": "Sub-task", "hierarchyLevel": -1})", FieldKind::ISSUE_TYPE) ==
	      "{'5', 'Sub-task', -1}");
	CHECK(Fits(R"({"id": "5", "name": "Task", "hierarchyLevel": 0})", FieldKind::ISSUE_TYPE) == "{'5', 'Task', 0}");
	CHECK(Fits(R"({"id": "5"})", FieldKind::ISSUE_TYPE) == "{'5', NULL, NULL}");
	for (auto level :
	     {R"("1")", "1.0", "2147483648", "-2147483649", "18446744073709551615", "100000000000000000000000"}) {
		DoesNotFit(string(R"({"id": "5", "hierarchyLevel": )") + level + "}", FieldKind::ISSUE_TYPE);
	}
}

TEST_CASE("lists", "[decode]") {
	CHECK(Fits(R"(["leak", "kühlung", ""])", FieldKind::TEXT_LIST) == "['leak', 'kühlung', '']");
	CHECK(Fits("[]", FieldKind::TEXT_LIST) == "[]");
	for (auto bad : {R"("leak")", "1", "{}", "[1]", R"(["a", null])", R"(["a", ["b"]])"}) {
		DoesNotFit(bad, FieldKind::TEXT_LIST);
	}
	CHECK(Fits(R"([{"id": "1", "name": "API"}, {"id": "2"}, {"id": "3", "name": "UI"}])", FieldKind::NAMED_LIST) ==
	      "{['1', '2', '3'], ['API', NULL, 'UI']}");
	CHECK(Fits(R"([{"id": "7", "value": "EMEA"}, {"id": "8", "value": "APAC"}])", FieldKind::OPTION_LIST) ==
	      "{['7', '8'], ['EMEA', 'APAC']}");
	CHECK(Fits(R"([{"accountId": "a1", "displayName": "Mara"}, {"accountId": "a2"}])", FieldKind::USER_LIST) ==
	      "{['a1', 'a2'], ['Mara', NULL]}");
	// sprint ids are numbers
	CHECK(Fits(R"([{"id": 1, "name": "S1", "state": "closed", "boardId": 1},
	               {"id": 12, "name": "S2 🎯", "state": "active"}])",
	           FieldKind::SPRINT_LIST) == "{['1', '12'], ['S1', 'S2 🎯'], ['closed', 'active']}");
	CHECK(Fits(R"([{"id": 3}])", FieldKind::SPRINT_LIST) == "{['3'], [NULL], [NULL]}");
	for (auto kind : {FieldKind::NAMED_LIST, FieldKind::OPTION_LIST, FieldKind::USER_LIST, FieldKind::SPRINT_LIST}) {
		CHECK(Fits("[]", kind).find("[]") != string::npos);
		// one bad element: no list that is one short
		for (auto bad : {"{}", R"("a")", R"([{"id": "1", "accountId": "1"}, null])",
		                 R"([{"id": "1", "accountId": "1"}, "2"])", R"([{"name": "x"}])"}) {
			DoesNotFit(bad, kind);
		}
	}
	DoesNotFit(R"([{"id": 1, "state": 2}])", FieldKind::SPRINT_LIST);
	// longer than a vector of DuckDB
	string many = "[";
	for (int i = 0; i < 5000; i++) {
		many += (i ? ",\"l" : "\"l") + std::to_string(i) + "\"";
	}
	Json doc(many + "]");
	Vector out(TypeOf(FieldKind::TEXT_LIST, RichText::TEXT));
	CHECK(DecodeField(doc.Root(), FieldKind::TEXT_LIST, RichText::TEXT, out, 0));
	const auto list = out.GetValue(0);
	REQUIRE(ListValue::GetChildren(list).size() == 5000);
	CHECK(Show(ListValue::GetChildren(list).back()) == "'l4999'");
}

TEST_CASE("rich text is its text, or the document", "[decode]") {
	const string doc =
	    R"({"version":1,"type":"doc","content":[{"type":"paragraph","content":[{"type":"text","text":"O-Ring gealtert"}]}]})";
	CHECK(Fits(doc, FieldKind::RICH_TEXT) == "'O-Ring gealtert'");
	CHECK(Fits(doc, FieldKind::RICH_TEXT, RichText::ADF) == "'" + doc + "'");
	CHECK(Fits(R"("h1. wiki")", FieldKind::RICH_TEXT) == "'h1. wiki'");
	CHECK(Fits(R"("h1. wiki")", FieldKind::RICH_TEXT, RichText::ADF) == R"('"h1. wiki"')");
	CHECK(Fits(R"({"type":"doc","content":[]})", FieldKind::RICH_TEXT) == "''");
	for (auto rich : {RichText::TEXT, RichText::ADF}) {
		for (auto bad : {"1", "true", "[]", "{}", R"({"type": "paragraph"})"}) {
			DoesNotFit(bad, FieldKind::RICH_TEXT, rich);
		}
	}
	string deep = R"({"type":"doc","content":[)";
	for (int i = 0; i < 1000; i++) {
		deep += R"({"type":"panel","content":[)";
	}
	for (int i = 0; i < 1000; i++) {
		deep += "]}";
	}
	deep += "]}";
	DoesNotFit(deep, FieldKind::RICH_TEXT);
}

TEST_CASE("anything else is its JSON", "[decode]") {
	CHECK(Fits(R"({"a": [1, "ü", null]})", FieldKind::JSON) == R"('{"a":[1,"ü",null]}')");
	CHECK(Fits("[]", FieldKind::JSON) == "'[]'");
	CHECK(Fits(R"("x")", FieldKind::JSON) == R"('"x"')");
	CHECK(Fits("false", FieldKind::JSON) == "'false'");
	// numbers that do not fit anywhere stay as they came
	CHECK(Fits("[100000000000000000000000,1e400]", FieldKind::JSON) == "'[100000000000000000000000,1e400]'");
}

TEST_CASE("values go to the row they are meant for", "[decode]") {
	Vector lists(TypeOf(FieldKind::SPRINT_LIST, RichText::TEXT));
	Vector texts(TypeOf(FieldKind::TEXT_LIST, RichText::TEXT));
	Json sprints(R"([[{"id": 1}, {"id": 2}], [], null, [{"id": 3}, {"id": 4}, {"id": 5}], "bad", [{"id": 6}]])");
	Json labels(R"([["a", "b"], [], null, ["c", "d", "e"], 1, ["f"]])");
	for (idx_t row = 0; row < 6; row++) {
		const bool fits = row != 4;
		CHECK(DecodeField(yyjson_arr_get(sprints.Root(), row), FieldKind::SPRINT_LIST, RichText::TEXT, lists, row) ==
		      fits);
		CHECK(DecodeField(yyjson_arr_get(labels.Root(), row), FieldKind::TEXT_LIST, RichText::TEXT, texts, row) ==
		      fits);
	}
	CHECK(Show(lists.GetValue(0)) == "{['1', '2'], [NULL, NULL], [NULL, NULL]}");
	CHECK(Show(lists.GetValue(2)) == "{[], [], []}");
	CHECK(Show(lists.GetValue(3)) == "{['3', '4', '5'], [NULL, NULL, NULL], [NULL, NULL, NULL]}");
	CHECK(Show(lists.GetValue(4)) == "NULL");
	CHECK(Show(lists.GetValue(5)) == "{['6'], [NULL], [NULL]}");
	CHECK(Show(texts.GetValue(0)) == "['a', 'b']");
	CHECK(Show(texts.GetValue(3)) == "['c', 'd', 'e']");
	CHECK(Show(texts.GetValue(5)) == "['f']");
}

// ------------------------------------------------------------------ jira_conversion_failures()

namespace {

class FailuresExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override {
		RegisterConversionFailures(loader);
	}
	string Name() override {
		return "jira_failures_test";
	}
	string Version() const override {
		return "test";
	}
};

//! The libduckdb of an extension's build can carry that extension (1.5.6): the copy under test is the one linked here.
DBConfig &WithoutLinkedExtensions(DBConfig &config) {
	config.options.load_extensions = false;
	return config;
}

struct Session {
	DBConfig config;
	DuckDB db {nullptr, &WithoutLinkedExtensions(config)};
	Connection con {db};
	Session() {
		db.LoadStaticExtension<FailuresExtension>();
	}
	//! The rows of a query, members separated by '|'.
	std::vector<string> Query(const string &sql) {
		auto result = con.Query(sql);
		INFO(result->ToString());
		REQUIRE_FALSE(result->HasError());
		std::vector<string> rows;
		for (auto &values : duckdb_compat::FetchRows(*result)) {
			string row;
			for (auto &v : values) {
				row += (row.empty() ? "" : "|") + (v.IsNull() ? "NULL" : v.ToString());
			}
			rows.push_back(row);
		}
		return rows;
	}
	void Record(const string &column, const string &id, const string &json) {
		Json value(json);
		RecordConversionFailure(*con.context, "issues", column, id, value.Root(), LogicalType::DOUBLE);
	}
};

} // namespace

TEST_CASE("a refused value is listed with its table, field and issue, per connection", "[failures]") {
	Session session;
	const string all = "SELECT * FROM jira_conversion_failures()";
	CHECK(session.Query(all).empty());
	session.Record("story_points", "10042", R"("many")");
	session.Record("assignee", "10043", R"({"name": 1e400})");
	CHECK(session.Query(all) == std::vector<string> {R"(issues|story_points|10042|"many"|DOUBLE)",
	                                                 R"(issues|assignee|10043|{"name":1e400}|DOUBLE)"});
	CHECK(session.Query("SELECT table_name, column_name, id, value, duckdb_type FROM jira_conversion_failures()")
	          .size() == 2);
	Connection other(session.db);
	auto elsewhere = other.Query("SELECT count(*) FROM jira_conversion_failures()");
	CHECK(duckdb_compat::FetchRows(*elsewhere)[0][0].ToString() == "0");
}

TEST_CASE("a long value is cut between two characters, and one that is no text is NULL", "[failures]") {
	Session session;
	string euros;
	for (int i = 0; i < 1000; i++) {
		euros += "€";
	}
	session.Record("a", "1", "\"a" + euros + "\""); // the limit falls inside a character
	const auto value = session.Query("SELECT value FROM jira_conversion_failures()").at(0);
	CHECK(value.size() <= 1003);
	CHECK(value.substr(0, 8) == "\"a€€");
	CHECK(value.substr(value.size() - 6) == "€..."); // no half a character
	Json bad("\"\xff\"", YYJSON_READ_ALLOW_INVALID_UNICODE);
	RecordConversionFailure(*session.con.context, "issues", "b", "2", bad.Root(), LogicalType::VARCHAR);
	CHECK(session.Query("SELECT value FROM jira_conversion_failures() WHERE column_name = 'b'") ==
	      std::vector<string> {"NULL"});
}

TEST_CASE("threads record at the same time, and the last 10000 are kept", "[failures]") {
	Session session;
	std::vector<std::thread> threads;
	for (int t = 0; t < 8; t++) {
		threads.emplace_back([&session, t] {
			Json value("true");
			for (int i = 0; i < 1500; i++) {
				RecordConversionFailure(*session.con.context, "issues", "c" + std::to_string(t), std::to_string(i),
				                        value.Root(), LogicalType::DOUBLE);
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(session.Query("SELECT count(*) FROM jira_conversion_failures()") == std::vector<string> {"10000"});
	session.Record("last", "1", "1");
	CHECK(session.Query("SELECT count(*), count(*) FILTER (column_name = 'last') FROM jira_conversion_failures()") ==
	      std::vector<string> {"10000|1"});
}
