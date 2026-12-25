#include <catch2/catch_test_macros.hpp>

#include "jira_transitions.hpp"

using namespace duckdb::jira;

namespace {

const std::string TO_DO = "10000", IN_PROGRESS = "10001", DONE = "10002";

TransitionWay Way(const std::string &id, const std::string &name, const std::string &to_id,
                  const std::string &to_name) {
	TransitionWay way;
	way.id = id;
	way.name = name;
	way.to_id = to_id;
	way.to_name = to_name;
	return way;
}

//! With a screen of these fields, of which some are required.
TransitionWay Screen(TransitionWay way, const std::map<std::string, std::string> &fields,
                     const std::set<std::string> &required) {
	way.fields_known = true;
	way.on_screen = fields;
	way.required = required;
	return way;
}

Wish ToDone() {
	Wish wish;
	wish.key = "SUP-7";
	wish.from_name = "In Progress";
	wish.to_id = DONE;
	wish.to_name = "Done";
	return wish;
}

const TransitionWay START = Way("11", "Start", IN_PROGRESS, "In Progress");
const TransitionWay BACK = Way("21", "Back", TO_DO, "To Do");
const TransitionWay CLOSE = Way("31", "Close", DONE, "Done");
const TransitionWay REJECT = Way("41", "Reject", DONE, "Done");

} // namespace

TEST_CASE("which way leads to a status", "[transitions]") {
	const std::string two = "2 transitions lead SUP-7 to 'Done': 'Close' (31), 'Reject' (41)";
	const std::string same = "3 transitions lead SUP-7 to 'Done': 'Close' (31), 'Reject' (41), 'Close' (51)";
	const auto run = [](const std::string &literal) {
		return "Choose one: SET jira_transition = " + literal + ", then run the UPDATE again";
	};
	const auto close_again = Way("51", "Close", DONE, "Done");
	struct Case {
		std::string what, preferred;
		std::vector<TransitionWay> ways;
		std::string id, mistake, advice;
	};
	const std::vector<Case> cases = {
	    {"several, no setting", "", {BACK, CLOSE, REJECT}, "", two, run("'Close'")},
	    {"several, by name", "Reject", {BACK, CLOSE, REJECT}, "41", "", ""},
	    {"several, by id", "41", {BACK, CLOSE, REJECT}, "41", "", ""},
	    {"several, none of that name", "Foo", {CLOSE, REJECT}, "", two + "; jira_transition is 'Foo'", run("'Close'")},
	    {"names are compared exactly",
		 "reject",
		 {CLOSE, REJECT},
		 "",
		 two + "; jira_transition is 'reject'",
		 run("'Close'")},
	    {"the setting names a way to elsewhere",
		 "Back",
		 {BACK, CLOSE, REJECT},
		 "",
		 two + "; jira_transition is 'Back'",
		 run("'Close'")},
	    {"a shared name does not choose",
		 "Close",
		 {CLOSE, REJECT, close_again},
		 "",
		 same + "; jira_transition is 'Close', which names 2 of them",
		 run("'31'")},
	    {"a shared name is not offered", "", {CLOSE, REJECT, close_again}, "", same, run("'31'")},
	    {"one of a shared name, by id", "51", {CLOSE, REJECT, close_again}, "51", "", ""},
	    {"the name that is not shared", "Reject", {CLOSE, REJECT, close_again}, "41", "", ""},
	    {"one way", "", {BACK, CLOSE}, "31", "", ""},
	    {"one way: the setting is not used", "Back", {BACK, CLOSE}, "31", "", ""},
	    {"one way that came twice", "", {CLOSE, CLOSE}, "31", "", ""},
	    {"an id goes before a name", "41", {Way("31", "41", DONE, "Done"), REJECT}, "41", "", ""},
	    {"a name that is another's id is not offered",
		 "",
		 {Way("31", "41", DONE, "Done"), REJECT},
		 "",
		 "2 transitions lead SUP-7 to 'Done': '41' (31), 'Reject' (41)",
		 run("'31'")},
	};
	for (auto &c : cases) {
		INFO(c.what);
		auto wish = ToDone();
		wish.preferred = c.preferred;
		const auto choice = ChooseWay(c.ways, wish);
		CHECK(choice.mistake == c.mistake);
		CHECK(choice.advice == c.advice);
		CHECK((choice.way ? choice.way->id : "") == c.id);
		if (choice.way) {
			CHECK(choice.way >= c.ways.data());
			CHECK(choice.way < c.ways.data() + c.ways.size());
		}
	}
}

TEST_CASE("a status that cannot be reached", "[transitions]") {
	struct Case {
		std::string what, from, to_id, to_name;
		std::vector<TransitionWay> ways;
		std::string mistake;
	};
	const auto other_done = Way("61", "Finish", "10036", "Done");
	const std::vector<Case> cases = {
	    {"one other",
		 "To Do",
		 DONE,
		 "Done",
		 {START},
		 "SUP-7 cannot go from 'To Do' to 'Done' in one step. Its workflow allows now: 'In Progress'"},
	    {"two others, one by two ways",
		 "In Progress",
		 "10009",
		 "Waiting",
		 {BACK, CLOSE, REJECT},
		 "SUP-7 cannot go from 'In Progress' to 'Waiting' in one step. Its workflow allows now: 'To Do', 'Done'"},
	    {"a way to where it is does not help",
		 "In Progress",
		 DONE,
		 "Done",
		 {START, BACK},
		 "SUP-7 cannot go from 'In Progress' to 'Done' in one step. Its workflow allows now: 'To Do'"},
	    {"nothing at all",
		 "To Do",
		 DONE,
		 "Done",
		 {},
		 "SUP-7 cannot go from 'To Do' to 'Done': Jira offers this login no transition from there"},
	    {"only a way to where it is",
		 "In Progress",
		 DONE,
		 "Done",
		 {START},
		 "SUP-7 cannot go from 'In Progress' to 'Done': Jira offers this login no transition from there"},
	    {"another status of the same name",
		 "To Do",
		 DONE,
		 "Done",
		 {START, other_done},
		 "SUP-7 cannot go from 'To Do' to 'Done' (10002) in one step. Its workflow allows now: 'In Progress' (10001), "
		 "'Done' (10036)"},
	    {"only the id is known",
		 "To Do",
		 DONE,
		 "",
		 {START},
		 "SUP-7 cannot go from 'To Do' to status 10002 in one step. Its workflow allows now: 'In Progress'"},
	    {"only the name is known",
		 "To Do",
		 "",
		 "Done",
		 {START},
		 "SUP-7 cannot go from 'To Do' to 'Done' in one step. Its workflow allows now: 'In Progress'"},
	};
	for (auto &c : cases) {
		INFO(c.what);
		auto wish = ToDone();
		wish.from_name = c.from;
		wish.to_id = c.to_id;
		wish.to_name = c.to_name;
		wish.preferred = "Start"; // never used here: it would send the issue somewhere else
		const auto choice = ChooseWay(c.ways, wish);
		CHECK(choice.mistake == c.mistake);
		CHECK(choice.advice.empty());
		CHECK(choice.way == nullptr);
	}

	auto by_name = ToDone();
	by_name.to_id.clear();
	const std::vector<TransitionWay> ways = {START, other_done};
	const auto choice = ChooseWay(ways, by_name);
	CHECK(choice.mistake.empty());
	CHECK(choice.way == &ways[1]);
}

TEST_CASE("a required field without a value", "[transitions]") {
	using Names = std::set<std::string>;
	const std::string start = "SUP-7 cannot go to 'Done': 'Close' (31) needs ",
	                  end = ", which this UPDATE does not set";
	const std::map<std::string, std::string> fields = {{"customfield_1", "Root cause"},
	                                                   {"customfield_2", "Team"},
	                                                   {"customfield_3", ""},
	                                                   {"resolution", "Resolution"}};
	struct Case {
		std::string what;
		Names required, sent, no_value;
		std::string mistake;
	};
	const std::vector<Case> cases = {
	    {"missing", {"customfield_1"}, {}, {"customfield_1"}, start + "Root cause" + end},
	    {"set", {"customfield_1"}, {"customfield_1"}, {"customfield_1"}, ""},
	    {"has a value, or that is not known", {"customfield_1"}, {}, {}, ""},
	    {"empty but not required", {"customfield_1"}, {}, {"customfield_2"}, ""},
	    {"another one is set", {"customfield_1"}, {"customfield_2"}, {"customfield_1"}, start + "Root cause" + end},
	    {"two",
		 {"customfield_1", "customfield_2"},
		 {},
		 {"customfield_1", "customfield_2"},
		 start + "Root cause and Team" + end},
	    {"three, one without a label",
		 {"customfield_1", "customfield_3", "resolution"},
		 {},
		 {"customfield_1", "customfield_3", "resolution"},
		 start + "Root cause, customfield_3 and Resolution" + end},
	};
	for (auto &c : cases) {
		INFO(c.what);
		auto wish = ToDone();
		wish.sent = c.sent;
		wish.no_value = c.no_value;
		const std::vector<TransitionWay> ways = {BACK, Screen(CLOSE, fields, c.required)};
		const auto choice = ChooseWay(ways, wish);
		CHECK(choice.mistake == c.mistake);
		CHECK(choice.advice.empty());
		CHECK((choice.way != nullptr) == c.mistake.empty());
	}

	// only the way that is taken counts: the other one's screen is not this issue's business
	auto wish = ToDone();
	wish.no_value = {"customfield_1"};
	const std::vector<TransitionWay> ways = {Screen(CLOSE, fields, {"customfield_1"}), REJECT};
	wish.preferred = "Reject";
	CHECK(ChooseWay(ways, wish).way == &ways[1]);
	wish.preferred = "Close";
	CHECK(ChooseWay(ways, wish).mistake == start + "Root cause" + end);
}

TEST_CASE("names that would break the text or the statement", "[transitions]") {
	struct Case {
		std::string name, shown, literal;
	};
	const std::vector<Case> cases = {
	    {"Won't Do", "'Won''t Do'", "'Won''t Do'"},
	    {"'; DROP TABLE x; --", "'''; DROP TABLE x; --'", "'''; DROP TABLE x; --'"},
	    {"a\\' \"b\" %s {0} $1", "'a\\'' \"b\" %s {0} $1'", "'a\\'' \"b\" %s {0} $1'"},
	    {"Schließen ✓", "'Schließen ✓'", "'Schließen ✓'"},
	    // what cannot be seen cannot be copied either: the id is offered
	    {"two\nlines", "'two lines'", "'31'"},
	    {std::string("nul\0byte", 8), "'nul byte'", "'31'"},
	    {"\xE2\x80\xAE"
		 "esolC",
		 "' esolC'", "'31'"},
	    {"broken \xFF", "'broken  '", "'31'"},
	    {"", "''", "'31'"},
	};
	for (auto &c : cases) {
		INFO(c.shown);
		auto wish = ToDone();
		const std::vector<TransitionWay> ways = {Way("31", c.name, DONE, "Done"), REJECT};
		auto choice = ChooseWay(ways, wish);
		CHECK(choice.mistake == "2 transitions lead SUP-7 to 'Done': " + c.shown + " (31), 'Reject' (41)");
		CHECK(choice.advice == "Choose one: SET jira_transition = " + c.literal + ", then run the UPDATE again");

		wish.preferred = c.name + "?"; // as it stands in the setting
		choice = ChooseWay(ways, wish);
		CHECK(choice.mistake.find("; jira_transition is " + c.shown.substr(0, c.shown.size() - 1) + "?'") !=
		      std::string::npos);

		wish = ToDone();
		wish.from_name = wish.to_name = c.name;
		wish.to_id = "10009";
		choice = ChooseWay({Way("71", "Go", "10008", "It's on")}, wish);
		if (!c.name.empty()) {
			CHECK(choice.mistake == "SUP-7 cannot go from " + c.shown + " to " + c.shown +
			                            " in one step. Its workflow allows now: 'It''s on'");
		}
	}

	const std::map<std::string, std::string> fields = {{"customfield_1", "Root\ncause"}};
	auto wish = ToDone();
	wish.no_value = {"customfield_1"};
	CHECK(ChooseWay({Screen(Way("31", "Won't Do", DONE, "It's done"), fields, {"customfield_1"})}, wish).mistake ==
	      "SUP-7 cannot go to 'It''s done': 'Won''t Do' (31) needs Root cause, which this UPDATE does not set");
}

TEST_CASE("the ways of one issue, with their fields", "[transitions]") {
	// after J-121; a screen as Jira documents it, not measured
	const std::string body = R"({"expand": "transitions", "transitions": [
	  {"id": "21", "name": "Back", "to": {"id": "10000", "name": "To Do"}, "hasScreen": false, "isAvailable": true,
	   "fields": {}},
	  {"id": "31", "name": "Close", "to": {"id": "10002", "name": "Done"}, "hasScreen": true, "isGlobal": false,
	   "fields": {
	     "resolution": {"required": true, "hasDefaultValue": false, "name": "Resolution", "key": "resolution"},
	     "customfield_1": {"required": true, "name": "Root cause"},
	     "customfield_2": {"required": true, "hasDefaultValue": true, "name": "Team"},
	     "customfield_3": {"required": false}}},
	  {"id": "41", "name": "Reject", "to": {"id": "10002", "name": "Done"}, "isAvailable": false},
	  {"id": "51", "to": {"id": "10001"}}]})";
	std::vector<TransitionWay> ways = {CLOSE};
	std::string error;
	REQUIRE(ReadWays(body, ways, error));
	REQUIRE(ways.size() == 3); // not the one that is not available

	CHECK(ways[0].id == "21");
	CHECK(ways[0].name == "Back");
	CHECK(ways[0].to_id == "10000");
	CHECK(ways[0].to_name == "To Do");
	CHECK_FALSE(ways[0].may_have_screen);
	CHECK(ways[0].fields_known);
	CHECK(ways[0].on_screen.empty());

	CHECK(ways[1].may_have_screen);
	CHECK(ways[1].fields_known);
	CHECK(ways[1].on_screen == std::map<std::string, std::string> {{"resolution", "Resolution"},
	                                                               {"customfield_1", "Root cause"},
	                                                               {"customfield_2", "Team"},
	                                                               {"customfield_3", "customfield_3"}});
	CHECK(ways[1].required == std::set<std::string> {"resolution", "customfield_1"});

	CHECK(ways[2].id == "51"); // nothing is said about a screen: there may be one
	CHECK(ways[2].may_have_screen);
	CHECK_FALSE(ways[2].fields_known);

	REQUIRE(ReadWays(R"({"transitions": []})", ways, error));
	CHECK(ways.empty());
}

TEST_CASE("the ways of many issues", "[transitions]") {
	const std::string body = R"({"issues": [
	  {"id": "10042", "key": "SUP-7", "transitions": [
	    {"id": "31", "name": "Close", "to": {"id": "10002", "name": "Done"}, "hasScreen": true}]},
	  {"id": "10043", "key": "SUP-8", "transitions": []}],
	  "issueErrors": [{"id": "10044", "errorMessage": "no"}]})";
	std::map<std::string, std::vector<TransitionWay>> ways = {{"1", {BACK}}}; // of the block before
	std::string error;
	REQUIRE(ReadWaysOfIssues(body, ways, error));
	REQUIRE(ways.size() == 3);
	REQUIRE(ways["10042"].size() == 1);
	CHECK(ways["10042"][0].name == "Close");
	CHECK(ways["10042"][0].may_have_screen);
	CHECK_FALSE(ways["10042"][0].fields_known);
	CHECK(ways["10043"].empty());
	CHECK(ways.count("10044") == 0); // not "no way": it was not read
}

TEST_CASE("transitions that cannot be read are no missing way", "[transitions]") {
	struct Case {
		std::string body, error;
	};
	const std::string one = R"({"id": "31", "name": "Close", "to": {"id": "10002", "name": "Done"}})";
	const std::string no_list = "Jira's transitions of an issue came without a list";
	for (auto &c : std::vector<Case> {
	         {"", no_list},
	         {"<html>", no_list},
	         {"[]", no_list},
	         {"{}", no_list},
	         {R"({"transitions": null})", no_list},
	         {R"({"transitions": {}})", no_list},
	         {R"({"transitions": [7]})", "Jira's transitions of an issue came with one that has no id"},
	         {R"({"transitions": [{"name": "Close"}]})", "Jira's transitions of an issue came with one that has no id"},
	         {R"({"transitions": [)" + one + R"(, {"id": "41", "name": "Reject", "to": null}]})",
			  "Jira's transition 41 of an issue names no status"},
	     }) {
		INFO(c.body);
		std::vector<TransitionWay> ways = {BACK};
		std::string error;
		CHECK_FALSE(ReadWays(c.body, ways, error));
		CHECK(error == c.error);
		CHECK(ways.size() == 1); // as it was
	}
	const std::string good = R"({"id": "10042", "transitions": [)" + one + "]}";
	const std::string no_issues = "Jira's transitions came without a list of issues";
	for (auto &c : std::vector<Case> {
	         {"", no_issues},
	         {R"({"issues": 1})", no_issues},
	         {R"({"issues": [)" + good + R"(, {"key": "SUP-8", "transitions": []}]})",
			  "Jira's transitions came with an issue that has no usable id"},
	         {R"({"issues": [)" + good + ", " + good + "]}", "Jira's transitions of issue 10042 came twice"},
	         {R"({"issues": [)" + good + R"(, {"id": "10043"}]})",
			  "Jira's transitions of issue 10043 came without a list"},
	         {R"({"issues": [{"id": "10043", "transitions": [{"id": "31"}]}]})",
			  "Jira's transition 31 of issue 10043 names no status"},
	     }) {
		INFO(c.body);
		std::map<std::string, std::vector<TransitionWay>> ways;
		std::string error;
		CHECK_FALSE(ReadWaysOfIssues(c.body, ways, error));
		CHECK(error == c.error);
		CHECK(ways.empty());
	}
}

TEST_CASE("two changes of status of one issue in one transaction", "[transitions]") {
	std::vector<TransitionWay> ways;
	std::string error;
	// To Do -> In Progress is chosen while staging
	REQUIRE(
	    ReadWays(R"({"transitions": [{"id": "11", "name": "Start", "to": {"id": "10001", "name": "In Progress"}}]})",
		         ways, error));
	auto first = ToDone();
	first.from_name = "To Do";
	first.to_id = IN_PROGRESS;
	first.to_name = "In Progress";
	const auto start = ChooseWay(ways, first);
	REQUIRE(start.way);
	CHECK(start.way->id == "11");

	// -> Done at COMMIT, from what the issue offers once the first is done
	REQUIRE(ReadWays(R"({"transitions": [
	  {"id": "31", "name": "Close", "to": {"id": "10002", "name": "Done"}},
	  {"id": "41", "name": "Reject", "to": {"id": "10002", "name": "Done"}}]})",
	                 ways, error));
	auto second = ToDone();
	auto choice = ChooseWay(ways, second);
	CHECK(choice.way == nullptr);
	CHECK(choice.mistake == "2 transitions lead SUP-7 to 'Done': 'Close' (31), 'Reject' (41)");
	second.preferred = "Reject"; // as the statement saw it
	choice = ChooseWay(ways, second);
	REQUIRE(choice.way);
	CHECK(choice.way->id == "41");
}

TEST_CASE("which field goes with what", "[transitions]") {
	using Ids = std::vector<std::string>;
	const std::map<std::string, std::string> fields = {
	    {"resolution", "Resolution"}, {"customfield_1", "Root cause"}, {"customfield_2", "Team"}};
	const auto full = Screen(CLOSE, fields, {"customfield_1"});
	const auto needs_resolution = Screen(CLOSE, {{"resolution", "Resolution"}}, {"resolution"});
	const auto no_resolution = Screen(CLOSE, {{"customfield_1", "Root cause"}}, {"customfield_1"});
	auto no_screen = CLOSE;
	no_screen.may_have_screen = false;
	struct Case {
		std::string what;
		const TransitionWay *way;
		Ids sent, edit, transition, after;
	};
	const std::vector<Case> cases = {
	    {"resolution on the screen", &full, {"resolution"}, {}, {"resolution"}, {}},
	    {"resolution required", &needs_resolution, {"resolution"}, {}, {"resolution"}, {}},
	    {"resolution not on the screen", &no_resolution, {"resolution"}, {}, {}, {"resolution"}},
	    {"no screen", &no_screen, {"summary", "resolution"}, {"summary"}, {}, {"resolution"}},
	    {"the screen is not known", &CLOSE, {"summary", "resolution"}, {"summary"}, {}, {"resolution"}},
	    {"in the status already", nullptr, {"summary", "resolution"}, {"summary"}, {}, {"resolution"}},
	    {"required goes along, optional is a silent edit",
		 &full,
		 {"summary", "customfield_2", "resolution", "customfield_1", "labels"},
		 {"summary", "customfield_2", "labels"},
		 {"resolution", "customfield_1"},
		 {}},
	    {"required but not sent", &full, {"summary"}, {"summary"}, {}, {}},
	    {"only the status", &full, {}, {}, {}, {}},
	};
	const auto ids = [](const std::vector<SentField> &sent) {
		Ids out;
		for (auto &field : sent) {
			out.push_back(field.id);
			CHECK(field.label == "label of " + field.id);
			CHECK(field.kind == FieldKind::NAMED);
			CHECK(field.json == "null"); // a field that is cleared goes the same way
		}
		return out;
	};
	for (auto &c : cases) {
		INFO(c.what);
		std::vector<SentField> sent;
		for (auto &id : c.sent) {
			SentField field;
			field.id = id;
			field.label = "label of " + id;
			field.kind = FieldKind::NAMED;
			field.json = "null";
			sent.push_back(field);
		}
		const auto split = Split(sent, c.way);
		CHECK(ids(split.edit) == c.edit);
		CHECK(ids(split.transition) == c.transition);
		CHECK(ids(split.after) == c.after);
		CHECK(split.edit.size() + split.transition.size() + split.after.size() == sent.size());
	}
}
