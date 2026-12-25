#include <catch2/catch_test_macros.hpp>
#include "jira_json.hpp"
#include "jira_verify.hpp"

using namespace duckdb::jira;

namespace {

SentField Field(FieldKind kind, const std::string &json, const std::string &names = "") {
	SentField field;
	field.id = "f";
	field.label = "Label";
	field.kind = kind;
	field.json = json;
	field.names = names;
	return field;
}

Verification Against(const SentField &sent, const std::string &stored) {
	const auto result = CompareStored({sent}, R"({"id":"1","fields":{"f":)" + stored + "}}");
	INFO(sent.json << " " << sent.names << " against " << stored << ": " << result.detail);
	CHECK(result.different.size() == (result.verification == Verification::DIFFERENT ? 1u : 0u));
	CHECK(result.detail.empty() == result.different.empty());
	CHECK(result.none_stored == (result.verification == Verification::DIFFERENT));
	return result.verification;
}

const Verification SAME = Verification::MATCHED;
const Verification OTHER = Verification::DIFFERENT;
const Verification NOBODY_KNOWS = Verification::UNVERIFIABLE;

std::string Doc(const std::string &text, const std::string &marks = "") {
	return R"({"type":"doc","version":1,"content":[{"type":"paragraph","content":[{"type":"text","text":")" + text +
	       "\"" + marks + "}]}]}";
}

} // namespace

TEST_CASE("an id that matches with another name is different", "[verify]") {
	auto sent = Field(FieldKind::NAMED, R"({"id":"2"})", R"(["High"])");
	CHECK(Against(sent, R"({"id":"2","name":"Low"})") == OTHER);
	CHECK(Against(sent, R"({"id":"2","name":"High","self":"x"})") == SAME);
	CHECK(Against(sent, R"({"id":"2","name":"HIGH"})") == SAME);
	CHECK(Against(sent, R"({"id":"3","name":"High"})") == OTHER);
	CHECK(Against(sent, R"({"id":"2"})") == NOBODY_KNOWS);
}

TEST_CASE("single values with a name", "[verify]") {
	CHECK(Against(Field(FieldKind::NAMED, R"({"name":"high"})"), R"({"id":"2","name":"High"})") == SAME);
	CHECK(Against(Field(FieldKind::STATUS, R"({"id":"3"})"), R"({"id":"3","name":"Done"})") == SAME);
	CHECK(Against(Field(FieldKind::ISSUE_TYPE, R"({"name":"Bug"})"), R"({"id":"1","name":"Task"})") == OTHER);
	CHECK(Against(Field(FieldKind::OPTION, R"({"value":"Gold"})"), R"({"id":"7","value":"Gold"})") == SAME);
	CHECK(Against(Field(FieldKind::OPTION, R"({"id":"7"})", R"(["Silver"])"), R"({"id":"7","value":"Gold"})") == OTHER);
	CHECK(Against(Field(FieldKind::PROJECT, R"({"key":"dev"})"), R"({"id":"10000","key":"DEV"})") == SAME);
	CHECK(Against(Field(FieldKind::ISSUE, R"({"id":"10001"})", R"(["DEV-4"])"), R"({"id":10001,"key":"DEV-4"})") ==
	      SAME);
	CHECK(Against(Field(FieldKind::ISSUE, R"({"key":"DEV-4"})"), "null") == OTHER);
	CHECK(Against(Field(FieldKind::USER, R"({"accountId":"5b"})", R"(["Priya"])"),
	              R"({"accountId":"5b","displayName":"Priya"})") == SAME);
	CHECK(Against(Field(FieldKind::USER, R"({"accountId":"5b"})", R"(["Priya"])"),
	              R"({"accountId":"5b","displayName":"Ben"})") == OTHER);
	CHECK(Against(Field(FieldKind::USER, R"({"accountId":"5b"})"), R"({"accountId":"5B"})") == OTHER);
}

TEST_CASE("text, numbers, dates and times", "[verify]") {
	CHECK(Against(Field(FieldKind::TEXT, R"("a \"b\" ü")"), R"("a \"b\" \u00fc")") == SAME);
	CHECK(Against(Field(FieldKind::TEXT, R"("a")"), R"("A")") == OTHER);
	CHECK(Against(Field(FieldKind::TEXT, R"("")"), "null") == SAME);
	CHECK(Against(Field(FieldKind::NUMBER, "3"), "3.0") == SAME);
	CHECK(Against(Field(FieldKind::NUMBER, "3.5"), "3") == OTHER);
	CHECK(Against(Field(FieldKind::NUMBER, "3.5"), R"("3.5")") == OTHER);
	CHECK(Against(Field(FieldKind::DATE, R"("2027-03-31")"), R"("2027-03-31")") == SAME);
	CHECK(Against(Field(FieldKind::DATE, R"("2027-03-31")"), R"("2027-04-01")") == OTHER);
	auto at = Field(FieldKind::TIMESTAMP, R"("2026-01-05T09:30:45.123+0000")");
	CHECK(Against(at, R"("2026-01-05T10:30:45.123+0100")") == SAME);
	CHECK(Against(at, R"("2026-01-05T09:30:00.000+0000")") == OTHER);
	CHECK(Against(at, R"("yesterday")") == NOBODY_KNOWS);
}

TEST_CASE("what was cleared", "[verify]") {
	for (auto kind : {FieldKind::TEXT, FieldKind::NUMBER, FieldKind::USER, FieldKind::NAMED, FieldKind::RICH_TEXT,
	                  FieldKind::DATE, FieldKind::JSON}) {
		CHECK(Against(Field(kind, "null"), "null") == SAME);
		CHECK(Against(Field(kind, "null"), "1") == OTHER);
	}
	for (auto kind : {FieldKind::TEXT_LIST, FieldKind::NAMED_LIST, FieldKind::OPTION_LIST, FieldKind::USER_LIST}) {
		CHECK(Against(Field(kind, "[]"), "[]") == SAME);
		CHECK(Against(Field(kind, "[]"), "null") == SAME);
		CHECK(Against(Field(kind, "[]"), R"(["a"])") != SAME);
	}
}

TEST_CASE("a parent that was cleared is left out of the issue", "[verify]") { // J-54
	auto parent = Field(FieldKind::ISSUE, "null");
	CHECK(CompareStored({parent}, R"({"id":"1","fields":{"summary":"x"}})").verification == SAME);
	CHECK(CompareStored({parent}, R"({"id":"1"})").verification == SAME);
	CHECK(CompareStored({parent}, "").verification == NOBODY_KNOWS); // no answer proves nothing
	CHECK(CompareStored({Field(FieldKind::ISSUE, R"({"id":"5"})")}, R"({"id":"1"})").verification == OTHER);
	CHECK(CompareStored({Field(FieldKind::NUMBER, "null")}, R"({"id":"1"})").verification == NOBODY_KNOWS);
}

TEST_CASE("rich text is compared as text", "[verify]") {
	auto sent = Field(FieldKind::RICH_TEXT, Doc("Seen twice"));
	CHECK(Against(sent, Doc("Seen twice", R"(,"marks":[{"type":"strong"}])")) == SAME);
	CHECK(Against(sent, R"("Seen twice")") == SAME);
	CHECK(Against(sent, Doc("Seen once")) == OTHER);
	CHECK(Against(sent, "null") == OTHER);
	CHECK(Against(sent, "7") == NOBODY_KNOWS);
	const std::string empty = R"({"type":"doc","version":1,"content":[]})";
	CHECK(Against(Field(FieldKind::RICH_TEXT, empty), "null") == SAME);
	// J-21: an empty paragraph loses its content
	CHECK(Against(Field(FieldKind::RICH_TEXT, R"({"type":"doc","content":[{"type":"paragraph","content":[]}]})"),
	              R"({"type":"doc","content":[{"type":"paragraph"}]})") == SAME);
}

TEST_CASE("labels are a set", "[verify]") {
	auto sent = Field(FieldKind::TEXT_LIST, R"(["b","a","b"])");
	CHECK(Against(sent, R"(["a","b"])") == SAME);
	CHECK(Against(sent, R"(["a"])") == OTHER);
	CHECK(Against(sent, R"(["a","b","c"])") == OTHER);
	CHECK(Against(sent, R"(["A","b"])") == OTHER);
	CHECK(Against(sent, "null") == OTHER);
	CHECK(Against(sent, R"("a b")") == NOBODY_KNOWS);
}

TEST_CASE("components, versions, options and users as sets", "[verify]") {
	auto by_id = Field(FieldKind::NAMED_LIST, R"([{"id":"1"},{"id":"2"}])", R"(["API","Pump"])");
	CHECK(Against(by_id, R"([{"id":"2","name":"Pump"},{"id":"1","name":"API"}])") == SAME);
	CHECK(Against(by_id, R"([{"id":"2","name":"API"},{"id":"1","name":"Pump"}])") == OTHER);
	CHECK(Against(by_id, R"([{"id":"1","name":"API"}])") == OTHER);
	CHECK(Against(by_id, R"([{"id":"1","name":"API"},{"id":"2","name":"Pump"},{"id":"3","name":"x"}])") == OTHER);
	CHECK(Against(Field(FieldKind::NAMED_LIST, R"([{"name":"api"}])"), R"([{"id":"1","name":"API"}])") == SAME);
	CHECK(Against(Field(FieldKind::OPTION_LIST, R"([{"value":"EMEA"}])"), R"([{"id":"1","value":"APAC"}])") == OTHER);
	CHECK(Against(Field(FieldKind::USER_LIST, R"([{"accountId":"a"}])"), R"([{"accountId":"a"}])") == SAME);
	CHECK(Against(Field(FieldKind::NAMED_LIST, R"([{"id":"1"}])"), R"([{"name":"API"}])") == NOBODY_KNOWS);
}

TEST_CASE("a sprint is among the stored ones", "[verify]") {
	const std::string stored = R"([{"id":1,"name":"S1","state":"closed"},{"id":2,"name":"S2","state":"active"}])";
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "2"), stored) == SAME);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "2", R"(["S2"])"), stored) == SAME);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "2", R"(["S1"])"), stored) == OTHER);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "3"), stored) == OTHER);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "3"), "null") == OTHER);
	// NULL takes the issue out of its open sprint; closed ones stay
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "null"), "null") == SAME);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "null"), R"([{"id":1,"state":"closed"}])") == SAME);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "null"), stored) == OTHER);
	CHECK(Against(Field(FieldKind::SPRINT_LIST, "null"), R"([{"id":1}])") == NOBODY_KNOWS);
}

TEST_CASE("JSON values: what was sent is in what is stored", "[verify]") {
	auto cascade = Field(FieldKind::JSON, R"({"value":"Europe","child":{"value":"North"}})");
	CHECK(Against(cascade, R"({"self":"x","id":"1","value":"Europe","child":{"id":"2","value":"North"}})") == SAME);
	CHECK(Against(cascade, R"({"value":"Europe","child":{"value":"South"}})") == OTHER);
	CHECK(Against(cascade, R"({"value":"Europe"})") == NOBODY_KNOWS);
	CHECK(Against(cascade, "null") == OTHER);
	CHECK(Against(Field(FieldKind::JSON, "[1,2]"), "[1,2.0]") == SAME);
	CHECK(Against(Field(FieldKind::JSON, "[1,2]"), "[2,1]") == OTHER);
	CHECK(Against(Field(FieldKind::JSON, "true"), "false") == OTHER);
}

TEST_CASE("an issue as a whole", "[verify]") {
	auto title = Field(FieldKind::TEXT, R"("new")");
	auto points = Field(FieldKind::NUMBER, "3");
	title.id = "summary";
	title.label = "Summary";
	points.id = "customfield_10016";
	points.label = "Story Points";

	const auto partly = CompareStored({title, points}, R"({"fields":{"summary":"new","customfield_10016":5}})");
	CHECK(partly.verification == OTHER);
	CHECK(partly.different == std::vector<std::string> {"Story Points"});
	CHECK(partly.detail == R"([{"field":"Story Points","sent":3,"stored":5}])");
	CHECK_FALSE(partly.none_stored);

	const auto none = CompareStored({title, points}, R"({"fields":{"summary":"old","customfield_10016":null}})");
	CHECK(none.different == std::vector<std::string> {"Summary", "Story Points"});
	CHECK(none.none_stored);

	// a field that is not there cannot be checked, and then nobody knows that nothing was stored
	const auto missing = CompareStored({title, points}, R"({"fields":{"summary":"new"}})");
	CHECK(missing.verification == NOBODY_KNOWS);
	CHECK_FALSE(missing.none_stored);
	const auto worse = CompareStored({title, points}, R"({"fields":{"summary":"old"}})");
	CHECK(worse.verification == OTHER);
	CHECK_FALSE(worse.none_stored);

	for (auto unreadable : {"", "<html>", "{}", R"({"fields":null})"}) {
		const auto nothing = CompareStored({title}, unreadable);
		CHECK(nothing.verification == NOBODY_KNOWS);
		CHECK_FALSE(nothing.none_stored);
	}
	CHECK(CompareStored({}, "{}").verification == SAME);
	CHECK_FALSE(CompareStored({}, "{}").none_stored);
}

TEST_CASE("the detail names both values and stays short", "[verify]") {
	const auto named = CompareStored({Field(FieldKind::NAMED, R"({"id":"2"})", R"(["High"])")},
	                                 R"({"fields":{"f":{"id":"2","name":"Low"}}})");
	CHECK(named.detail ==
	      R"([{"field":"Label","sent":{"id":"2"},"names":["High"],"stored":{"id":"2","name":"Low"}}])");

	std::string umlauts;
	for (int i = 0; i < 3000; i++) {
		umlauts += "ü";
	}
	std::vector<SentField> sent;
	std::string stored;
	for (int i = 0; i < 20; i++) {
		auto field = Field(FieldKind::TEXT, "\"x" + umlauts + "\"");
		field.id = "f" + std::to_string(i);
		field.label = field.id;
		sent.push_back(field);
		stored += (i ? ",\"" : "\"") + field.id + "\":\"y\"";
	}
	const auto result = CompareStored(sent, "{\"fields\":{" + stored + "}}");
	CHECK(result.different.size() == 20);
	CHECK(result.detail.size() <= 4096);
	CHECK(result.detail.size() > 1000);
	auto doc = ReadJson(result.detail); // valid JSON, so no character was cut in two
	CHECK(duckdb_yyjson::yyjson_is_arr(JsonRoot(doc)));
}
