#include <catch2/catch_test_macros.hpp>
#include "jira_columns.hpp"
#include "jira_filter.hpp"
#include "random_input.hpp"

#include <algorithm>
#include <set>

using namespace duckdb::jira;

static FieldMeta Custom(int number, const std::string &name, const std::string &type = "number") {
	FieldMeta f;
	f.id = "customfield_" + std::to_string(number);
	f.name = name;
	f.custom = true;
	f.type = type;
	return f;
}

static FieldMeta System(const std::string &id, const std::string &type, const std::string &items = "") {
	FieldMeta f;
	f.id = id;
	f.name = "Übersetzt";
	f.type = type;
	f.items = items;
	return f;
}

static std::vector<std::string> Names(const std::vector<FieldMeta> &fields) {
	std::vector<std::string> out;
	for (auto &c : BuildColumns(fields)) {
		out.push_back(c.name);
	}
	return out;
}

TEST_CASE("labels become snake_case", "[columns]") {
	CHECK(SnakeCase("Story Points") == "story_points");
	CHECK(SnakeCase("  Kühl-Typ (°C) ") == "kuehl_typ_c");
	CHECK(SnakeCase("Größe") == "groesse");
	CHECK(SnakeCase("STRASSE ÄÖÜẞ") == "strasse_aeoeuess");
	CHECK(SnakeCase("Élément à vérifier") == "element_a_verifier");
	CHECK(SnakeCase("CustomerTier") == "customertier"); // case carries no meaning in a label
	CHECK(SnakeCase("2nd level") == "_2nd_level");
	CHECK(SnakeCase("🚀 Launch 🚀 date") == "launch_date");
	CHECK(SnakeCase("🚀") == "");
	CHECK(SnakeCase("") == "");
	CHECK(SnakeCase("\xFF\xFEok") == "ok");
}

TEST_CASE("the field list is parsed", "[columns]") {
	std::vector<FieldMeta> fields;
	std::string error;
	REQUIRE(ParseFields(R"([
	  {"id":"summary","key":"summary","name":"Summary","custom":false,"schema":{"type":"string","system":"summary"}},
	  {"id":"parent","name":"Parent","custom":false},
	  {"id":"customfield_10021","name":"Regions","custom":true,
	   "schema":{"type":"array","items":"option","custom":"com.atlassian.jira.plugin.system.customfieldtypes:multiselect","customId":10021}}])",
	                    fields, error));
	REQUIRE(fields.size() == 3);
	CHECK(fields[0].id == "summary");
	CHECK(fields[0].type == "string");
	CHECK_FALSE(fields[0].custom);
	CHECK(fields[1].type.empty());
	CHECK(fields[2].custom);
	CHECK(fields[2].name == "Regions");
	CHECK(fields[2].items == "option");
	CHECK(fields[2].custom_type == "com.atlassian.jira.plugin.system.customfieldtypes:multiselect");
}

TEST_CASE("a body that is no field list is an error", "[columns]") {
	std::vector<FieldMeta> fields;
	std::string error;
	CHECK_FALSE(ParseFields("<html>", fields, error));
	CHECK(error == "the list of fields is not a JSON array");
	CHECK_FALSE(ParseFields(R"({"errorMessages":[]})", fields, error));
	CHECK_FALSE(ParseFields(R"([{"name":"x"}])", fields, error));
	CHECK(error == "the list of fields has an entry without an id");
}

TEST_CASE("schemas decide the kind of a field", "[columns]") {
	const std::string types = "com.atlassian.jira.plugin.system.customfieldtypes:";
	CHECK(KindOf(System("summary", "string")) == FieldKind::TEXT);
	CHECK(KindOf(System("description", "string")) == FieldKind::RICH_TEXT);
	CHECK(KindOf(System("environment", "string")) == FieldKind::RICH_TEXT);
	CHECK(KindOf(System("duedate", "date")) == FieldKind::DATE);
	CHECK(KindOf(System("created", "datetime")) == FieldKind::TIMESTAMP);
	CHECK(KindOf(System("assignee", "user")) == FieldKind::USER);
	CHECK(KindOf(System("status", "status")) == FieldKind::STATUS);
	CHECK(KindOf(System("priority", "priority")) == FieldKind::NAMED);
	CHECK(KindOf(System("issuetype", "issuetype")) == FieldKind::ISSUE_TYPE);
	CHECK(KindOf(System("resolution", "resolution")) == FieldKind::NAMED);
	CHECK(KindOf(System("project", "project")) == FieldKind::PROJECT);
	CHECK(KindOf(System("parent", "")) == FieldKind::ISSUE);
	CHECK(KindOf(System("labels", "array", "string")) == FieldKind::TEXT_LIST);
	CHECK(KindOf(System("fixVersions", "array", "version")) == FieldKind::NAMED_LIST);
	CHECK(KindOf(System("components", "array", "component")) == FieldKind::NAMED_LIST);
	CHECK(KindOf(System("timespent", "number")) == FieldKind::NUMBER);
	CHECK(KindOf(System("issuelinks", "array", "issuelinks")) == FieldKind::JSON);
	CHECK(KindOf(System("votes", "votes")) == FieldKind::JSON);
	auto textarea = Custom(1, "x", "string");
	textarea.custom_type = types + "textarea";
	CHECK(KindOf(textarea) == FieldKind::RICH_TEXT);
	textarea.custom_type = types + "textfield";
	CHECK(KindOf(textarea) == FieldKind::TEXT);
	CHECK(KindOf(Custom(1, "x", "option")) == FieldKind::OPTION);
	CHECK(KindOf(Custom(1, "x", "option-with-child")) == FieldKind::JSON); // a cascading select has two levels
	auto list = Custom(1, "x", "array");
	list.items = "option";
	CHECK(KindOf(list) == FieldKind::OPTION_LIST);
	list.items = "user";
	CHECK(KindOf(list) == FieldKind::USER_LIST);
	list.items = "json";
	CHECK(KindOf(list) == FieldKind::JSON);
	list.custom_type = "com.pyxis.greenhopper.jira:gh-sprint";
	CHECK(KindOf(list) == FieldKind::SPRINT_LIST); // it has a state besides id and name
	CHECK(KindOf(Custom(1, "x", "something-new")) == FieldKind::JSON);
}

TEST_CASE("system columns are named after their id, not their translated label", "[columns]") {
	CHECK(Names({System("summary", "string"), System("issuetype", "issuetype"), System("fixVersions", "array"),
	             System("versions", "array"), System("duedate", "date"), System("resolutiondate", "datetime"),
	             System("timeoriginalestimate", "number"), System("statuscategorychangedate", "datetime"),
	             System("issuelinks", "array")}) ==
	      std::vector<std::string> {"summary", "issue_type", "due_date", "resolved", "fix_versions", "affects_versions",
	                                "issue_links", "status_category_changed", "time_original_estimate"});
	CHECK(Names({System("issuekey", ""), System("comment", "comments-page"), System("worklog", "array")}).empty());
}

TEST_CASE("statusCategory is no column: status.category says it", "[columns]") {
	CHECK(Names({System("statusCategory", "statusCategory"), System("statuscategorychangedate", "datetime")}) ==
	      std::vector<std::string> {"status_category_changed"});
	// a custom field may be called like that
	CHECK(Names({Custom(5, "Status Category")}) == std::vector<std::string> {"status_category"});
}

static Pred Compare(const std::string &field, FieldKind kind, FieldPart part, PredOp op,
                    std::vector<std::string> values = {}) {
	Pred p;
	p.op = op;
	p.field_id = field;
	p.kind = kind;
	p.part = part;
	p.values = std::move(values);
	return p;
}

TEST_CASE("status, issue type and sprint are not filtered by their members yet", "[columns][filter]") {
	// Jira translates the names, and which ids show one is not looked up yet (package 2A): refused, never guessed
	const auto pushed = [](const Pred &p) {
		return Translate(p, SiteFacts()).pushed;
	};
	for (auto op : {PredOp::EQ, PredOp::IN}) {
		for (auto part : {FieldPart::VALUE, FieldPart::ID, FieldPart::KEY, FieldPart::NAME, FieldPart::CATEGORY}) {
			CHECK(pushed(Compare("status", FieldKind::STATUS, part, op, {"Done"})) == Pushed::REFUSED);
			CHECK(pushed(Compare("issuetype", FieldKind::ISSUE_TYPE, part, op, {"Bug"})) == Pushed::REFUSED);
		}
	}
	for (auto op : {PredOp::EQ, PredOp::IN, PredOp::HAS_ELEMENT, PredOp::IS_NOT_NULL, PredOp::IS_NULL}) {
		for (auto part : {FieldPart::VALUE, FieldPart::ID, FieldPart::NAME, FieldPart::STATE}) {
			CHECK(pushed(Compare("customfield_10020", FieldKind::SPRINT_LIST, part, op, {"12"})) == Pushed::REFUSED);
		}
	}
}

TEST_CASE("status and type are never NULL, so no test for it is sent", "[columns][filter]") {
	for (auto kind : {FieldKind::STATUS, FieldKind::ISSUE_TYPE}) {
		CHECK(Translate(Compare("status", kind, FieldPart::VALUE, PredOp::IS_NOT_NULL), SiteFacts()).pushed ==
		      Pushed::REFUSED);
	}
}

TEST_CASE("the order of the columns does not depend on the order of Jira's answer", "[columns]") {
	// the usual system fields first, the others by their id, custom fields by number: new ones come last
	std::vector<FieldMeta> fields {Custom(10100, "B"),          Custom(9999, "Z"),
	                               System("votes", "votes"),    System("created", "datetime"),
	                               System("aaa", "string"),     System("status", "status"),
	                               System("summary", "string"), Custom(10020, "A")};
	const std::vector<std::string> expected {"summary", "status", "created", "aaa", "votes", "z", "a", "b"};
	CHECK(Names(fields) == expected);
	std::reverse(fields.begin(), fields.end());
	CHECK(Names(fields) == expected);
}

TEST_CASE("clashing names get the field's number", "[columns]") {
	CHECK(Names({Custom(10016, "Story Points"), Custom(10030, "Severity")}) ==
	      std::vector<std::string> {"story_points", "severity"});
	const std::vector<std::string> both {"story_points_10016", "story_points_10031"};
	CHECK(Names({Custom(10016, "Story Points"), Custom(10031, "story-points")}) == both);
	CHECK(Names({Custom(10031, "story-points"), Custom(10016, "Story Points")}) ==
	      std::vector<std::string> {"story_points_10016", "story_points_10031"});
	// a system field and the table's own columns keep their names
	CHECK(Names({Custom(7, "Summary"), System("summary", "string"), Custom(8, "Key"), Custom(9, "ID")}) ==
	      std::vector<std::string> {"summary", "summary_7", "key_8", "id_9"});
	CHECK(Names({Custom(12, "🚀")}) == std::vector<std::string> {"customfield_12"});
	// a label that looks like another field's way out
	CHECK(Names({Custom(1, "x"), Custom(2, "x"), Custom(3, "x 1")}) ==
	      std::vector<std::string> {"x_1", "x_2", "x_1_3"});
}

TEST_CASE("column names are unique for any labels", "[columns][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(3000); i++) {
		std::vector<FieldMeta> fields {System("summary", "string"), System("status", "status")};
		for (int n = rng.Int(1, 12); n > 0; n--) {
			fields.push_back(
			    Custom(n, rng.Text({"x", " ", "1", "2", "3", "_", "11", "summary", "status", "ü", "🚀", "key"}, 4)));
		}
		auto names = Names(fields);
		REQUIRE(names.size() == fields.size());
		REQUIRE(std::set<std::string>(names.begin(), names.end()).size() == names.size());
		for (auto &name : names) {
			REQUIRE_FALSE(name.empty());
			REQUIRE(name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos);
		}
	}
}
