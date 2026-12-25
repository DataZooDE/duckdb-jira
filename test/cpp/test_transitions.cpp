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
