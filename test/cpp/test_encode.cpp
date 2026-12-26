#include <catch2/catch_test_macros.hpp>
#include <initializer_list>
#include "jira_encode.hpp"

using namespace duckdb::jira;

namespace {

WrittenValue::Part P(const std::string &text) {
	WrittenValue::Part part;
	part.null = false;
	part.text = text;
	return part;
}

WrittenValue::Part NullPart() {
	return WrittenValue::Part();
}

std::vector<WrittenValue::Part> Parts(std::initializer_list<const char *> texts) {
	std::vector<WrittenValue::Part> parts;
	for (auto text : texts) {
		parts.push_back(P(text));
	}
	return parts;
}

WrittenValue Null() {
	return WrittenValue();
}

WrittenValue Scalar(const std::string &text) {
	WrittenValue v;
	v.null = false;
	v.text = P(text);
	return v;
}

WrittenValue Struct(const char *id, const char *name) {
	WrittenValue v;
	v.null = false;
	v.written_as_struct = true;
	if (id) {
		v.id = P(id);
	}
	if (name) {
		v.name = P(name);
	}
	return v;
}

WrittenValue List(std::vector<WrittenValue::Part> texts) {
	WrittenValue v;
	v.null = false;
	v.texts_null = false;
	v.texts = std::move(texts);
	return v;
}

WrittenValue Lists(const std::vector<WrittenValue::Part> *ids, const std::vector<WrittenValue::Part> *names) {
	WrittenValue v;
	v.null = false;
	v.written_as_struct = true;
	if (ids) {
		v.ids_null = false;
		v.ids = *ids;
	}
	if (names) {
		v.names_null = false;
		v.names = *names;
	}
	return v;
}

WrittenValue Ids(std::vector<WrittenValue::Part> ids) {
	return Lists(&ids, nullptr);
}

WrittenValue Names(std::vector<WrittenValue::Part> names) {
	return Lists(nullptr, &names);
}

WrittenValue Both(std::vector<WrittenValue::Part> ids, std::vector<WrittenValue::Part> names) {
	return Lists(&ids, &names);
}

FieldColumn Column(FieldKind kind, const std::string &id = "customfield_1") {
	return FieldColumn {"col", id, "Label", kind};
}

SentField Sent(FieldKind kind, const WrittenValue &value, bool is_document = false) {
	SentField out;
	std::string mistake;
	const bool ok = EncodeField(Column(kind), value, is_document, out, mistake);
	INFO(mistake);
	REQUIRE(ok);
	CHECK(out.id == "customfield_1");
	CHECK(out.label == "Label");
	CHECK(out.kind == kind);
	return out;
}

std::string Json(FieldKind kind, const WrittenValue &value, bool is_document = false) {
	return Sent(kind, value, is_document).json;
}

std::string Mistake(FieldKind kind, const WrittenValue &value, bool is_document = false) {
	SentField out;
	std::string mistake;
	CHECK_FALSE(EncodeField(Column(kind), value, is_document, out, mistake));
	CHECK(out.json.empty());
	return mistake;
}

const std::string NOTHING = "the struct has neither id nor name (a subquery that finds nothing gives NULL). Check the "
                            "lookup, or set col = NULL to clear the field";
const std::string NO_KEY = "the struct has neither id nor key (a subquery that finds nothing gives NULL). Check the "
                           "lookup, or set col = NULL to clear the field";
//! Every issue has a project, a type and a status: they cannot be cleared.
std::string Lookup(const std::string &advice) {
	return advice.substr(0, advice.find(", or set"));
}
const std::string HOLE = "the list holds a NULL. Take it out: list_filter(<list>, x -> x IS NOT NULL)";
const std::string SPRINT = "write the id of one sprint, {'id': ['12']}; the ids are in the table sprints";
const std::string WHO = "write {'id': '<account id>'}; the ids are in the table users";
const std::string UTF8 = "the text is not valid UTF-8";

} // namespace

TEST_CASE("a struct without id and name is a mistake, not null", "[encode]") {
	for (auto kind : {FieldKind::USER, FieldKind::NAMED, FieldKind::OPTION}) {
		CHECK(Mistake(kind, Struct(nullptr, nullptr)) == NOTHING);
		CHECK(Mistake(kind, Struct("", nullptr)) == NOTHING);
		CHECK(Mistake(kind, Struct(nullptr, "")) == NOTHING);
		CHECK(Mistake(kind, Struct("1", "")) == NOTHING);
	}
	CHECK(Mistake(FieldKind::ISSUE, Struct(nullptr, nullptr)) == NO_KEY);
	CHECK(Mistake(FieldKind::ISSUE, Struct("", "DEV")) == NO_KEY);
	CHECK(Mistake(FieldKind::PROJECT, Struct(nullptr, nullptr)) == Lookup(NO_KEY));
	CHECK(Mistake(FieldKind::PROJECT, Struct("", "DEV")) == Lookup(NO_KEY));
	CHECK(Mistake(FieldKind::ISSUE_TYPE, Struct(nullptr, nullptr)) == Lookup(NOTHING));
	CHECK(Mistake(FieldKind::STATUS, Struct("1", "")) == Lookup(NOTHING));
	for (auto kind : {FieldKind::NAMED_LIST, FieldKind::OPTION_LIST, FieldKind::USER_LIST, FieldKind::SPRINT_LIST}) {
		CHECK(Mistake(kind, Lists(nullptr, nullptr)) == NOTHING);
	}
	CHECK(Mistake(FieldKind::NAMED_LIST, Ids(Parts({""}))) == NOTHING);
}

TEST_CASE("NULL clears, a list with an empty list", "[encode]") {
	for (auto kind : {FieldKind::TEXT, FieldKind::RICH_TEXT, FieldKind::NUMBER, FieldKind::DATE, FieldKind::TIMESTAMP,
	                  FieldKind::USER, FieldKind::NAMED, FieldKind::OPTION, FieldKind::PROJECT, FieldKind::ISSUE,
	                  FieldKind::JSON, FieldKind::ISSUE_TYPE, FieldKind::STATUS, FieldKind::SPRINT_LIST}) {
		CHECK(Json(kind, Null()) == "null");
	}
	for (auto kind : {FieldKind::TEXT_LIST, FieldKind::NAMED_LIST, FieldKind::OPTION_LIST, FieldKind::USER_LIST}) {
		CHECK(Json(kind, Null()) == "[]");
	}
}

TEST_CASE("text, numbers, dates and times", "[encode]") {
	CHECK(Json(FieldKind::TEXT, Scalar("a \"b\" \\ c\n\t\x01 Kühl 🔥")) ==
	      "\"a \\\"b\\\" \\\\ c\\n\\t\\u0001 Kühl 🔥\"");
	CHECK(Json(FieldKind::TEXT, Scalar("")) == "\"\"");
	CHECK(Json(FieldKind::NUMBER, Scalar("3.0")) == "3.0");
	CHECK(Json(FieldKind::NUMBER, Scalar("-1e+30")) == "-1e+30");
	for (auto bad : {"nan", "inf", "-inf", "", "1,5", "\"1\""}) {
		CHECK(Mistake(FieldKind::NUMBER, Scalar(bad)) == "'" + std::string(bad) + "' is not a number that Jira takes");
	}
	CHECK(Json(FieldKind::DATE, Scalar("2027-03-31")) == "\"2027-03-31\"");
	CHECK(Mistake(FieldKind::DATE, Scalar("infinity")) == "'infinity' is not a date that Jira takes");
	CHECK(Json(FieldKind::TIMESTAMP, Scalar("2026-01-05T09:30:45.123+0000")) == "\"2026-01-05T09:30:45.123+0000\"");
	CHECK(Mistake(FieldKind::TIMESTAMP, Scalar("2026-01-05 09:30")) ==
	      "'2026-01-05 09:30' is not a time that Jira takes");
}

TEST_CASE("rich text as text and as a document", "[encode]") {
	CHECK(Json(FieldKind::RICH_TEXT, Scalar("a\nb")) ==
	      R"({"version":1,"type":"doc","content":[{"type":"paragraph","content":[{"type":"text","text":"a"},)"
	      R"({"type":"hardBreak"},{"type":"text","text":"b"}]}]})");
	const std::string doc = R"({"type":"doc","version":1,"content":[{"type":"rule"}]})";
	CHECK(Json(FieldKind::RICH_TEXT, Scalar(doc), true) == doc);
	// without RICH_TEXT 'adf' the same characters are only text
	CHECK(Json(FieldKind::RICH_TEXT, Scalar(doc)).find(R"(\"rule\")") != std::string::npos);
	const std::string not_one = "the value is not an Atlassian document ({\"type\": \"doc\", ...})";
	for (auto bad : {"text", "\"text\"", "{}", "[]", "{\"type\":\"doc\"", R"({"type":"doc","a":"\ud83d"})"}) {
		CHECK(Mistake(FieldKind::RICH_TEXT, Scalar(bad), true) == not_one);
	}
}

TEST_CASE("half a character is refused, not repaired", "[encode]") {
	const std::string half = "a\xED\xA0\xBD"; // U+D83D alone
	CHECK(Mistake(FieldKind::TEXT, Scalar(half)) == UTF8);
	CHECK(Mistake(FieldKind::RICH_TEXT, Scalar(half)) == UTF8);
	CHECK(Mistake(FieldKind::TEXT_LIST, List({P("ok"), P(half)})) == UTF8);
	CHECK(Mistake(FieldKind::NAMED, Struct(nullptr, half.c_str())) == UTF8);
	CHECK(Mistake(FieldKind::NAMED_LIST, Names({P("\xFF")})) == UTF8);
	CHECK(Mistake(FieldKind::JSON, Scalar("\"" + half + "\"")) == UTF8);
}

TEST_CASE("values with a name: the id is sent, the name beside it is kept", "[encode]") {
	auto priority = Sent(FieldKind::NAMED, Struct("2", "High"));
	CHECK(priority.json == R"({"id":"2"})");
	CHECK(priority.names == R"(["High"])");
	CHECK(Sent(FieldKind::NAMED, Struct("2", nullptr)).names.empty());
	CHECK(Json(FieldKind::NAMED, Struct(nullptr, "High")) == R"({"name":"High"})");
	CHECK(Json(FieldKind::ISSUE_TYPE, Struct(nullptr, "Bug")) == R"({"name":"Bug"})");
	CHECK(Json(FieldKind::STATUS, Struct(nullptr, "Done")) == R"({"name":"Done"})");
	CHECK(Json(FieldKind::OPTION, Struct("100300", "Gold")) == R"({"id":"100300"})");
	CHECK(Json(FieldKind::OPTION, Struct(nullptr, "Gold \"+\"")) == R"({"value":"Gold \"+\""})");
	CHECK(Json(FieldKind::PROJECT, Struct("10000", "DEV")) == R"({"id":"10000"})");
	CHECK(Sent(FieldKind::PROJECT, Struct("10000", "DEV")).names == R"(["DEV"])");
	CHECK(Json(FieldKind::PROJECT, Struct(nullptr, "DEV")) == R"({"key":"DEV"})");
	CHECK(Json(FieldKind::ISSUE, Struct(nullptr, "DEV-4")) == R"({"key":"DEV-4"})");
}

TEST_CASE("users: the name is looked up before the value is encoded", "[encode]") {
	auto user = Sent(FieldKind::USER, Struct("5b10", "Priya Raman"));
	CHECK(user.json == R"({"accountId":"5b10"})");
	CHECK(user.names == R"(["Priya Raman"])");
	CHECK(Mistake(FieldKind::USER, Struct(nullptr, "Priya Raman")) == WHO);
	CHECK(Json(FieldKind::USER_LIST, Ids(Parts({"a", "b"}))) == R"([{"accountId":"a"},{"accountId":"b"}])");
	CHECK(Mistake(FieldKind::USER_LIST, Names(Parts({"Priya Raman"}))) == WHO);
}

TEST_CASE("lists of components, versions and options", "[encode]") {
	CHECK(Json(FieldKind::NAMED_LIST, Names(Parts({"API", "Firmware"}))) == R"([{"name":"API"},{"name":"Firmware"}])");
	auto both = Sent(FieldKind::NAMED_LIST, Both(Parts({"1", "2"}), Parts({"API", "Firmware"})));
	CHECK(both.json == R"([{"id":"1"},{"id":"2"}])");
	CHECK(both.names == R"(["API","Firmware"])");
	CHECK(Json(FieldKind::OPTION_LIST, Names(Parts({"EMEA"}))) == R"([{"value":"EMEA"}])");
	CHECK(Json(FieldKind::OPTION_LIST, Ids(Parts({"100310"}))) == R"([{"id":"100310"}])");
	// an issue without any reads as two empty lists, and writing that back is no mistake
	CHECK(Json(FieldKind::NAMED_LIST, Both({}, {})) == "[]");
	CHECK(Json(FieldKind::NAMED_LIST, Names({})) == "[]");
}

TEST_CASE("lists of different length and NULL in a list are mistakes", "[encode]") {
	CHECK(Mistake(FieldKind::NAMED_LIST, Both(Parts({"1"}), Parts({"Pump", "API"}))) ==
	      "id has 1 value and name has 2. Write one of them: {'name': ['Pump', 'API']}");
	CHECK(Mistake(FieldKind::OPTION_LIST, Both(Parts({"1", "2"}), {})) ==
	      "id has 2 values and name has 0. Write one of them: {'id': ['1', '2']}");
	CHECK(Mistake(FieldKind::NAMED_LIST, Both({}, Parts({"O'Ring"}))) ==
	      "id has 0 values and name has 1. Write one of them: {'name': ['O''Ring']}");
	CHECK(Mistake(FieldKind::TEXT_LIST, List({P("a"), NullPart()})) == HOLE);
	CHECK(Mistake(FieldKind::NAMED_LIST, Names({NullPart()})) == HOLE);
	CHECK(Mistake(FieldKind::NAMED_LIST, Ids({P("1"), NullPart()})) == HOLE);
	CHECK(Mistake(FieldKind::USER_LIST, Ids({NullPart()})) == HOLE);
	CHECK(Mistake(FieldKind::NAMED_LIST, Both(Parts({"1"}), {NullPart()})) == HOLE);
}

TEST_CASE("labels", "[encode]") {
	CHECK(Json(FieldKind::TEXT_LIST, List(Parts({"a", "b\"c", "a"}))) == R"(["a","b\"c","a"])");
	CHECK(Json(FieldKind::TEXT_LIST, List({})) == "[]");
}

TEST_CASE("the sprint is the number of one", "[encode]") {
	CHECK(Json(FieldKind::SPRINT_LIST, Ids(Parts({"12"}))) == "12");
	auto named = Sent(FieldKind::SPRINT_LIST, Both(Parts({"2"}), Parts({"DEV Sprint 2"})));
	CHECK(named.json == "2");
	CHECK(named.names == R"(["DEV Sprint 2"])");
	CHECK(Mistake(FieldKind::SPRINT_LIST, Names(Parts({"Sprint 12"}))) == SPRINT);
	CHECK(Mistake(FieldKind::SPRINT_LIST, Ids(Parts({"12", "13"}))) == SPRINT);
	CHECK(Mistake(FieldKind::SPRINT_LIST, Ids({})) == SPRINT);
	CHECK(Mistake(FieldKind::SPRINT_LIST, Both(Parts({"12"}), Parts({"a", "b"}))) == SPRINT);
	for (auto bad : {"twelve", "012", "-1", "1.5"}) {
		CHECK(Mistake(FieldKind::SPRINT_LIST, Ids(Parts({bad}))) == SPRINT);
	}
	CHECK(Mistake(FieldKind::SPRINT_LIST, Ids({NullPart()})) == HOLE);
}

TEST_CASE("fields without a kind of their own take JSON, such as a cascading select", "[encode]") {
	const std::string cascade = R"({"value":"Europe","child":{"value":"Nord- & Südamerika"}})";
	CHECK(Json(FieldKind::JSON, Scalar(cascade)) == cascade);
	CHECK(Mistake(FieldKind::JSON, Scalar("Europe")) == "the value is not JSON");
}

TEST_CASE("columns that cannot be written", "[encode]") {
	for (auto id : {"id", "key", "issuekey", "created", "updated", "resolutiondate", "creator",
	                "statuscategorychangedate", "lastViewed", "subtasks", "issuelinks", "attachment", "votes",
	                "watches", "timespent", "progress", "aggregatetimespent", "workratio"}) {
		INFO(id);
		CHECK(ColumnMistake(Column(FieldKind::JSON, id), true) == "Jira sets this column itself");
		CHECK(ColumnMistake(Column(FieldKind::JSON, id), false) == "Jira sets this column itself");
	}
	CHECK(ColumnMistake(Column(FieldKind::PROJECT, "project"), false) ==
	      "moving an issue is not supported; move it in Jira");
	CHECK(ColumnMistake(Column(FieldKind::PROJECT, "project"), true).empty());
	CHECK(ColumnMistake(Column(FieldKind::STATUS, "status"), true) ==
	      "a new issue starts in the first status of its workflow. Leave status out and UPDATE it after COMMIT");
	CHECK(ColumnMistake(Column(FieldKind::STATUS, "status"), false).empty());
	for (auto id : {"summary", "labels", "resolution", "reporter", "timetracking", "customfield_10016"}) {
		CHECK(ColumnMistake(Column(FieldKind::TEXT, id), true).empty());
		CHECK(ColumnMistake(Column(FieldKind::TEXT, id), false).empty());
	}
}

TEST_CASE("the marker", "[encode]") {
	CHECK(std::string(MARKER_KEY) == "duckdb-jira");
	CHECK(Marker("0b6f", 3) == R"({"commit":"0b6f","row":3})");
	std::string commit;
	size_t seq = 0;
	REQUIRE(ReadMarker(Marker("a\"b", 1000), commit, seq));
	CHECK(commit == "a\"b");
	CHECK(seq == 1000);
	for (auto bad : {"", "null", "[]", "{}", R"({"commit":"x"})", R"({"row":3})", R"({"commit":"","row":3})",
	                 R"({"commit":7,"row":3})", R"({"commit":"x","row":"3"})", R"({"commit":"x","row":0})",
	                 R"({"commit":"x","row":-1})", R"({"commit":"x","row":1.5})"}) {
		INFO(bad);
		CHECK_FALSE(ReadMarker(bad, commit, seq));
	}
	CHECK(commit == "a\"b");
	CHECK(seq == 1000);
}

TEST_CASE("the bodies of the writes", "[encode]") {
	StagedChange first;
	first.seq = 1;
	first.fields = {{"project", "Project", FieldKind::PROJECT, R"({"key":"DEV"})"},
	                {"summary", "Summary", FieldKind::TEXT, R"("a \"b\"")"},
	                {"duedate", "Due date", FieldKind::DATE, "null"}};
	first.fields[0].names = R"(["not sent"])";
	StagedChange second;
	second.seq = 2;
	second.fields = {{"customfield_10016", "Story Points", FieldKind::NUMBER, "3.0"}};
	const std::string one = R"({"fields":{"project":{"key":"DEV"},"summary":"a \"b\"","duedate":null},)"
	                        R"("properties":[{"key":"duckdb-jira","value":{"commit":"c1","row":1}}]})";
	const std::string two = R"({"fields":{"customfield_10016":3.0},)"
	                        R"("properties":[{"key":"duckdb-jira","value":{"commit":"c1","row":2}}]})";
	CHECK(BodyOfCreates({&first, &second}, "c1") == "{\"issueUpdates\":[" + one + "," + two + "]}");
	CHECK(BodyOfEdit(second) == R"({"fields":{"customfield_10016":3.0}})");

	StagedChange transition;
	transition.transition_id = "31";
	CHECK(BodyOfTransition(transition) == R"({"transition":{"id":"31"}})");
	transition.fields = {{"resolution", "Resolution", FieldKind::NAMED, R"({"name":"Done"})"}};
	CHECK(BodyOfTransition(transition) == R"({"transition":{"id":"31"},"fields":{"resolution":{"name":"Done"}}})");

	// the fields of a comment or worklog are the members of the request
	StagedChange comment;
	comment.seq = 4;
	comment.fields = {{"body", "Body", FieldKind::RICH_TEXT, R"({"type":"doc"})"}};
	CHECK(BodyOfComment(comment, "c1") ==
	      R"({"body":{"type":"doc"},"properties":[{"key":"duckdb-jira","value":{"commit":"c1","row":4}}]})");
	comment.fields = {{"timeSpentSeconds", "Time", FieldKind::NUMBER, "3600"},
	                  {"started", "Started", FieldKind::TIMESTAMP, R"("2026-01-05T09:30:45.123+0000")"}};
	CHECK(BodyOfWorklog(comment, "c1") == R"({"timeSpentSeconds":3600,"started":"2026-01-05T09:30:45.123+0000",)"
	                                      R"("properties":[{"key":"duckdb-jira","value":{"commit":"c1","row":4}}]})");
}

TEST_CASE("the body of a link: the issue that has the outward phrase is the inwardIssue of Jira", "[encode]") {
	StagedChange c;
	c.op = ChangeOp::LINK;
	c.issue_id = "10001";
	c.linked_id = "10002";
	c.link_type = "Blocks";
	CHECK(BodyOfLink(c) == R"({"type":{"name":"Blocks"},"inwardIssue":{"id":"10001"},"outwardIssue":{"id":"10002"}})");
	c.link_outward = false;
	CHECK(BodyOfLink(c) == R"({"type":{"name":"Blocks"},"inwardIssue":{"id":"10002"},"outwardIssue":{"id":"10001"}})");
}
