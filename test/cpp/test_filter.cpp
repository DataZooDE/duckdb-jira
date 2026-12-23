#include <catch2/catch_test_macros.hpp>
#include "jira_filter.hpp"
#include "jira_jql.hpp"
#include "jira_time.hpp"
#include "random_input.hpp"

#include <cmath>
#include <functional>
#include <map>

using namespace duckdb::jira;

namespace {

Pred P(const std::string &field, FieldKind kind, FieldPart part, PredOp op, std::vector<std::string> values = {}) {
	Pred p;
	p.op = op;
	p.field_id = field;
	p.kind = kind;
	p.part = part;
	p.values = std::move(values);
	return p;
}

Pred Group(PredOp op, std::vector<Pred> children) {
	Pred p;
	p.op = op;
	p.children = std::move(children);
	return p;
}

//! A term that needs no list of names.
Pred Label(const std::string &label) {
	return P("labels", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::HAS_ELEMENT, {label});
}

Pred Gold(PredOp op, std::vector<std::string> values) {
	return P("customfield_10030", FieldKind::OPTION, FieldPart::NAME, op, std::move(values));
}

Pred Status(PredOp op, std::vector<std::string> names) {
	return P("status", FieldKind::STATUS, FieldPart::NAME, op, std::move(names));
}

Pred Category(PredOp op, std::vector<std::string> values) {
	return P("status", FieldKind::STATUS, FieldPart::CATEGORY, op, std::move(values));
}

Pred ProjectKey(PredOp op, std::vector<std::string> keys) {
	return P("project", FieldKind::PROJECT, FieldPart::KEY, op, std::move(keys));
}

const Pred SUMMARY = P("summary", FieldKind::TEXT, FieldPart::VALUE, PredOp::EQ, {"x"}); // is never sent

Pred Created(PredOp op, const std::string &time) {
	return P("created", FieldKind::TIMESTAMP, FieldPart::VALUE, op, {time});
}

Pred Points(PredOp op, std::vector<std::string> values) {
	return P("customfield_10016", FieldKind::NUMBER, FieldPart::VALUE, op, std::move(values));
}

SiteFacts At(const UtcOffsetAt &offset_at) {
	SiteFacts facts;
	facts.offset_at = offset_at;
	return facts;
}

//! A site with two statuses named "Done", a priority whose name is the id of another one, and two projects.
SiteFacts Known() {
	SiteFacts facts;
	facts.ids_of = [](const std::string &field, const std::string &name, std::vector<std::string> &ids) {
		static const std::map<std::string, std::vector<std::string>> lists {{"status Done", {"10001", "10007"}},
		                                                                    {"status To Do", {"10000"}},
		                                                                    {"issuetype Bug", {"10004"}},
		                                                                    {"priority High", {"2"}},
		                                                                    {"priority Low", {"4"}},
		                                                                    {"priority 4", {"10100"}},
		                                                                    {"priority 3", {"3"}},
		                                                                    {"priority Odd", {"3"}},
		                                                                    {"resolution Fixed", {"10200"}}};
		auto found = lists.find(field + " " + name);
		ids = found == lists.end() ? std::vector<std::string>() : found->second;
		return !ids.empty();
	};
	facts.project_id = [](const std::string &key, std::string &id) {
		id = key == "SUP" ? "10000" : key == "DEV" ? "10001" : "";
		return !id.empty();
	};
	return facts;
}

//! The JQL of a filter that must be sent as a superset.
std::string Superset(const Pred &p, const SiteFacts &facts) {
	auto t = Translate(p, facts);
	CHECK(t.pushed == Pushed::SUPERSET);
	CHECK_FALSE(t.nothing);
	return t.jql;
}

std::string Superset(const Pred &p, const UtcOffsetAt &offset_at = nullptr) {
	return Superset(p, At(offset_at));
}

bool Refused(const Pred &p, const SiteFacts &facts = SiteFacts()) {
	auto t = Translate(p, facts);
	return t.pushed == Pushed::REFUSED && t.jql.empty() && !t.check && !t.nothing;
}

bool FindsNothing(const Pred &p, const SiteFacts &facts) {
	auto t = Translate(p, facts);
	return t.nothing && t.jql.empty() && t.pushed == Pushed::SUPERSET && !t.check;
}

bool Berlin(int64_t utc_seconds, int &minutes) { // 2026 only
	const bool summer = utc_seconds >= 1774746000 && utc_seconds < 1792890000;
	minutes = summer ? 120 : 60;
	return true;
}

} // namespace

TEST_CASE("names of statuses, types, priorities and resolutions are sent as all ids that show them", "[filter]") {
	const auto facts = Known();
	CHECK(Superset(Status(PredOp::EQ, {"Done"}), facts) == "status IN (10001, 10007)");
	CHECK(Superset(Status(PredOp::IN, {"To Do", "Done", "To Do"}), facts) == "status IN (10000, 10001, 10007)");
	CHECK(Superset(P("issuetype", FieldKind::ISSUE_TYPE, FieldPart::NAME, PredOp::EQ, {"Bug"}), facts) ==
	      "issuetype IN (10004)");
	auto priority = [](PredOp op, std::vector<std::string> names) {
		return P("priority", FieldKind::NAMED, FieldPart::NAME, op, std::move(names));
	};
	CHECK(Superset(priority(PredOp::EQ, {"High"}), facts) == "priority IN (2)");
	CHECK(Superset(P("resolution", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {"Fixed"}), facts) ==
	      "resolution IN (10200)");
	CHECK_FALSE(Translate(Status(PredOp::EQ, {"Done"}), facts).check); // the ids are from Jira's own list

	CHECK(Refused(Status(PredOp::EQ, {"Nope"}), facts));
	CHECK(Refused(Status(PredOp::IN, {"Done", "Nope"}), facts)); // one unknown name refuses all of it
	CHECK(Refused(Status(PredOp::EQ, {"done"}), facts));
	CHECK(Refused(Status(PredOp::IN, {}), facts));
	CHECK(Refused(Status(PredOp::EQ, {"To Do", "Done"}), facts));
	CHECK(Refused(Status(PredOp::NOT_IN, {"Done"}), facts));
	CHECK(Refused(Status(PredOp::LT, {"Done"}), facts));
	CHECK(Refused(P("status", FieldKind::STATUS, FieldPart::VALUE, PredOp::EQ, {"Done"}), facts));
	CHECK(Refused(P("customfield_1", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {"High"}), facts));

	// 4 is the id of "Low" and the name of another priority: JQL could take it for the name
	CHECK(Refused(priority(PredOp::EQ, {"Low"}), facts));
	CHECK(Superset(priority(PredOp::EQ, {"4"}), facts) == "priority IN (10100)");
	CHECK(Superset(priority(PredOp::EQ, {"Odd"}), facts) == "priority IN (3)"); // both readings are the same one
}

TEST_CASE("a list that does not give proper ids is not used", "[filter]") {
	SiteFacts facts;
	std::vector<std::string> answer;
	facts.ids_of = [&](const std::string &, const std::string &name, std::vector<std::string> &ids) {
		ids = answer;
		return name == "Done";
	};
	for (auto &bad : std::vector<std::vector<std::string>> {{}, {""}, {"x"}, {"1", "1 OR 1"}}) {
		answer = bad;
		CHECK(Refused(Status(PredOp::EQ, {"Done"}), facts));
	}
	facts.project_id = [](const std::string &, std::string &id) {
		id = "x";
		return true;
	};
	CHECK(Refused(ProjectKey(PredOp::EQ, {"SUP"}), facts));
}

TEST_CASE("ids of statuses, types, priorities and resolutions", "[filter]") {
	auto id = [](const std::string &field, FieldKind kind, PredOp op, std::vector<std::string> ids) {
		return P(field, kind, FieldPart::ID, op, std::move(ids));
	};
	CHECK(Superset(id("status", FieldKind::STATUS, PredOp::EQ, {"10001"})) == "status IN (10001)");
	CHECK(Superset(id("issuetype", FieldKind::ISSUE_TYPE, PredOp::IN, {"1", "2"})) == "issuetype IN (1, 2)");
	CHECK(Superset(id("priority", FieldKind::NAMED, PredOp::EQ, {"2"})) == "priority IN (2)");
	CHECK(Superset(id("resolution", FieldKind::NAMED, PredOp::EQ, {"10200"})) == "resolution IN (10200)");
	// nobody has said that this id exists
	CHECK(Translate(id("status", FieldKind::STATUS, PredOp::EQ, {"10001"}), SiteFacts()).check);
	CHECK(Refused(id("priority", FieldKind::NAMED, PredOp::EQ, {"4"}), Known())); // the name of another one
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::IN, {"1", "x"})));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::EQ, {"01"})));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::NOT_IN, {"1"})));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::GT, {"1"})));
}

TEST_CASE("status categories are sent by id, negated ones as all others", "[filter]") {
	CHECK(Superset(Category(PredOp::EQ, {"new"})) == "statusCategory IN (2)");
	CHECK(Superset(Category(PredOp::EQ, {"done"})) == "statusCategory IN (3)");
	CHECK(Superset(Category(PredOp::EQ, {"indeterminate"})) == "statusCategory IN (4)");
	CHECK(Superset(Category(PredOp::EQ, {"undefined"})) == "statusCategory IN (1)");
	CHECK(Superset(Category(PredOp::IN, {"indeterminate", "new"})) == "statusCategory IN (2, 4)");
	CHECK(Superset(Category(PredOp::NOT_IN, {"done"})) == "statusCategory IN (1, 2, 4)");
	CHECK(Superset(Category(PredOp::NOT_IN, {"new", "done"})) == "statusCategory IN (1, 4)");
	CHECK(Superset(Category(PredOp::NOT_IN, {"new", "indeterminate", "done"})) == "statusCategory IN (1)");
	CHECK(Superset(Category(PredOp::NOT_IN, {"undefined"})) == "statusCategory IN (1, 2, 3, 4)"); // always with 1
	CHECK_FALSE(Translate(Category(PredOp::NOT_IN, {"done"}), SiteFacts()).check);
	for (auto op : {PredOp::EQ, PredOp::IN, PredOp::NOT_IN}) {
		CHECK(Refused(Category(op, {"Done"}))); // FindMistake says it
		CHECK(Refused(Category(op, {})));
	}
	CHECK(Refused(Category(PredOp::GT, {"done"})));
	CHECK(Refused(Category(PredOp::IS_NOT_NULL, {})));
	CHECK(Refused(P("priority", FieldKind::NAMED, FieldPart::CATEGORY, PredOp::EQ, {"done"})));
}

TEST_CASE("options are sent by name and checked", "[filter]") {
	CHECK(Superset(Gold(PredOp::EQ, {"Gold \"Plus\""})) == R"(cf[10030] = "Gold \"Plus\"")");
	CHECK(Superset(Gold(PredOp::IN, {"Gold", "Silver"})) == R"(cf[10030] IN ("Gold", "Silver"))");
	CHECK(Translate(Gold(PredOp::EQ, {"Gold"}), SiteFacts()).check);
	CHECK(Refused(Gold(PredOp::NOT_IN, {"Gold"})));
	CHECK(Refused(Gold(PredOp::IS_NULL, {})));
	CHECK(Refused(P("customfield_10030", FieldKind::OPTION, FieldPart::ID, PredOp::EQ, {"10001"})));
}

TEST_CASE("names that JQL reads as something else are not sent", "[filter]") {
	const std::vector<std::string> misread {"10001", // could be an id
	                                        "",           " Done", "Done\t", "Done\u00A0",
	                                        "\u3000Done", "Empty", "NULL",   std::string("a\0b", 3),
	                                        "cut \uFFFD"}; // the scan writes this character for half a one
	for (auto &name : misread) {
		INFO(name);
		CHECK(Refused(Gold(PredOp::EQ, {name})));
		CHECK(Refused(Gold(PredOp::IN, {"Gold", name})));
		CHECK(Refused(Label(name)));
	}
	CHECK(Refused(P("statusCategory", FieldKind::OPTION, FieldPart::NAME, PredOp::EQ, {"Done"}))); // unknown to us
}

TEST_CASE("texts are not sent: ~ is a fuzzy word search and = does not exist for them", "[filter]") {
	CHECK(Refused(P("summary", FieldKind::TEXT, FieldPart::VALUE, PredOp::EQ, {"Pump"})));
	CHECK(Refused(P("description", FieldKind::RICH_TEXT, FieldPart::VALUE, PredOp::EQ, {"Pump"})));
	CHECK(Refused(P("description", FieldKind::RICH_TEXT, FieldPart::VALUE, PredOp::IS_NOT_NULL)));
	CHECK(Refused(P("customfield_1", FieldKind::JSON, FieldPart::VALUE, PredOp::IS_NOT_NULL)));
}

TEST_CASE("projects are sent by id; keys that nobody can see are left out", "[filter]") {
	const auto facts = Known();
	CHECK(Superset(ProjectKey(PredOp::EQ, {"SUP"}), facts) == "project IN (10000)");
	CHECK(Superset(ProjectKey(PredOp::IN, {"SUP", "HR", "DEV"}), facts) == "project IN (10000, 10001)");
	CHECK_FALSE(Translate(ProjectKey(PredOp::EQ, {"SUP"}), facts).check);
	CHECK(FindsNothing(ProjectKey(PredOp::EQ, {"HR"}), facts));
	CHECK(FindsNothing(ProjectKey(PredOp::IN, {"HR", "sup"}), facts));
	CHECK(Refused(ProjectKey(PredOp::NOT_IN, {"SUP"}), facts));
	auto by_id = P("project", FieldKind::PROJECT, FieldPart::ID, PredOp::IN, {"10000", "10009"});
	CHECK(Superset(by_id) == "project IN (10000, 10009)");
	CHECK(Translate(by_id, SiteFacts()).check);
	CHECK(Refused(P("project", FieldKind::PROJECT, FieldPart::ID, PredOp::EQ, {"SUP"}), facts));
	// a project's key wins over another project's name, so a name can find the wrong project
	CHECK(Refused(P("project", FieldKind::PROJECT, FieldPart::NAME, PredOp::EQ, {"Support"}), facts));
	CHECK(Refused(P("customfield_1", FieldKind::PROJECT, FieldPart::KEY, PredOp::EQ, {"SUP"}), facts));
}

TEST_CASE("issues and parents", "[filter]") {
	CHECK(Superset(P("issuekey", FieldKind::ISSUE, FieldPart::KEY, PredOp::IN, {"SUP-1", "A_2B-30"})) ==
	      R"(issuekey IN ("SUP-1", "A_2B-30"))");
	CHECK(Superset(P("issuekey", FieldKind::ISSUE, FieldPart::ID, PredOp::EQ, {"10001"})) == "issuekey = 10001");
	auto parent = [](FieldPart part, PredOp op, std::vector<std::string> values) {
		return P("parent", FieldKind::ISSUE, part, op, std::move(values));
	};
	CHECK(Superset(parent(FieldPart::KEY, PredOp::EQ, {"DEV-7"})) == R"(parent = "DEV-7")");
	CHECK(Superset(parent(FieldPart::ID, PredOp::EQ, {"10007"})) == "parent = 10007");
	// in a list /jql/parse does not report an issue that the user cannot see (J-6); alone it does
	CHECK(Superset(parent(FieldPart::KEY, PredOp::IN, {"DEV-7", "HR-1"})) ==
	      R"((parent = "DEV-7" OR parent = "HR-1"))");
	CHECK(Translate(parent(FieldPart::KEY, PredOp::IN, {"DEV-7", "HR-1"}), SiteFacts()).check);
	CHECK(Refused(parent(FieldPart::KEY, PredOp::IN, {"DEV-7", "x"})));
	CHECK(Refused(parent(FieldPart::VALUE, PredOp::IS_NOT_NULL, {})));
	CHECK(Refused(parent(FieldPart::VALUE, PredOp::IS_NULL, {})));
	CHECK(Refused(P("issuekey", FieldKind::ISSUE, FieldPart::KEY, PredOp::GT, {"SUP-1"}))); // SQL compares texts
	for (auto bad : {"SUP", "sup-1", "SUP-", "-1", "SUP-01", "SUP-1x", "SUP-1 ", "1"}) {
		INFO(bad);
		CHECK(Refused(P("issuekey", FieldKind::ISSUE, FieldPart::KEY, PredOp::EQ, {bad})));
	}
	for (auto bad : {"", "x", "01", "-1", "1 OR 1=1", "12345678901234567890"}) {
		INFO(bad);
		CHECK(Refused(P("issuekey", FieldKind::ISSUE, FieldPart::ID, PredOp::EQ, {bad})));
	}
}

TEST_CASE("users", "[filter]") {
	CHECK(Superset(P("assignee", FieldKind::USER, FieldPart::ID, PredOp::EQ, {"557058:0a1b-2c"})) ==
	      R"(assignee = "557058:0a1b-2c")");
	auto two = P("customfield_7", FieldKind::USER, FieldPart::ID, PredOp::IN, {"a-1", "b-2"});
	CHECK(Superset(two) == R"((cf[7] = "a-1" OR cf[7] = "b-2"))");
	CHECK(Translate(two, SiteFacts()).check);
	auto everybody = Known();
	everybody.ids_of = [](const std::string &, const std::string &, std::vector<std::string> &ids) {
		ids = {"557058:0a1b-2c"};
		return true;
	};
	CHECK(Refused(P("assignee", FieldKind::USER, FieldPart::NAME, PredOp::EQ, {"Mara Lindqvist"}), everybody)); // M-22
	CHECK(Refused(P("assignee", FieldKind::USER, FieldPart::ID, PredOp::EQ, {"currentUser()"})));
}

TEST_CASE("elements of lists", "[filter]") {
	CHECK(Superset(P("labels", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::HAS_ELEMENT, {"leak"})) ==
	      R"(labels = "leak")");
	CHECK(Superset(P("fixVersions", FieldKind::NAMED_LIST, FieldPart::NAME, PredOp::HAS_ELEMENT, {"2.1"})) ==
	      R"(fixVersion = "2.1")");
	CHECK(Superset(P("components", FieldKind::NAMED_LIST, FieldPart::NAME, PredOp::HAS_ELEMENT, {"API"})) ==
	      R"(component = "API")");
	CHECK(Superset(P("customfield_10021", FieldKind::OPTION_LIST, FieldPart::NAME, PredOp::HAS_ELEMENT, {"EMEA"})) ==
	      R"(cf[10021] = "EMEA")");
	CHECK(Translate(Label("leak"), SiteFacts()).check);
	CHECK(Refused(P("components", FieldKind::NAMED_LIST, FieldPart::ID, PredOp::HAS_ELEMENT, {"10001"})));
	CHECK(Refused(P("customfield_8", FieldKind::USER_LIST, FieldPart::ID, PredOp::HAS_ELEMENT, {"a-1"})));
	CHECK(Refused(P("customfield_9", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::HAS_ELEMENT, {"x"})));
	CHECK(Refused(P("customfield_10010", FieldKind::NAMED_LIST, FieldPart::NAME, PredOp::HAS_ELEMENT, {"Sprint 1"})));
	CHECK(Refused(P("labels", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::EQ, {"leak"})));
	CHECK(Refused(P("labels", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::IS_NOT_NULL)));
}

TEST_CASE("sprints wait for M-16", "[filter]") {
	auto sprint = [](FieldPart part, const std::string &value) {
		return P("customfield_10020", FieldKind::SPRINT_LIST, part, PredOp::HAS_ELEMENT, {value});
	};
	const auto by_id = sprint(FieldPart::ID, "12"), active = sprint(FieldPart::STATE, "active");
	SiteFacts past, open;
	past.past_sprints = true;
	open.open_sprints = true;
	CHECK(Superset(by_id, past) == "sprint = 12");
	CHECK(Superset(active, open) == "sprint IN openSprints()");
	CHECK(Translate(by_id, past).check);
	CHECK(Refused(by_id, open));
	CHECK(Refused(active, past));
	past.open_sprints = true;
	CHECK(Refused(sprint(FieldPart::ID, "x"), past));
	CHECK(Refused(sprint(FieldPart::STATE, "closed"), past));
	CHECK(Refused(sprint(FieldPart::STATE, "Active"), past));
	CHECK(Refused(sprint(FieldPart::NAME, "Sprint 12"), past)); // names are not unique
}

TEST_CASE("only an empty resolution is sent, once M-4 allows it", "[filter]") {
	auto null = [](const std::string &field, FieldKind kind, FieldPart part = FieldPart::VALUE) {
		return P(field, kind, part, PredOp::IS_NULL);
	};
	SiteFacts facts;
	CHECK(Refused(null("resolution", FieldKind::NAMED), facts));
	facts.empty_resolution = true;
	CHECK(Superset(null("resolution", FieldKind::NAMED), facts) == "resolution IS EMPTY");
	CHECK(
	    Refused(null("resolution", FieldKind::NAMED, FieldPart::NAME), facts)); // also NULL if only the name is missing
	CHECK(Refused(null("priority", FieldKind::NAMED), facts));
	CHECK(Refused(null("assignee", FieldKind::USER), facts));
	CHECK(Refused(null("duedate", FieldKind::DATE), facts));
}

TEST_CASE("what is NULL for DuckDB is empty for Jira in these fields", "[filter]") {
	CHECK(Superset(P("resolution", FieldKind::NAMED, FieldPart::VALUE, PredOp::IS_NOT_NULL)) ==
	      "resolution IS NOT EMPTY");
	CHECK(Superset(P("assignee", FieldKind::USER, FieldPart::NAME, PredOp::IS_NOT_NULL)) == "assignee IS NOT EMPTY");
	CHECK(Superset(P("customfield_1", FieldKind::NUMBER, FieldPart::VALUE, PredOp::IS_NOT_NULL)) ==
	      "cf[1] IS NOT EMPTY");
	CHECK(Translate(P("customfield_1", FieldKind::NUMBER, FieldPart::VALUE, PredOp::IS_NOT_NULL), SiteFacts()).check);
	CHECK_FALSE(Translate(P("duedate", FieldKind::DATE, FieldPart::VALUE, PredOp::IS_NOT_NULL), SiteFacts()).check);
}

TEST_CASE("times are widened to whole minutes in the user's time zone", "[filter]") {
	const std::string t = "2026-01-05T09:30:45.123+0000";
	CHECK(Superset(Created(PredOp::GE, t), Berlin) == R"(created >= "2026-01-05 10:30")");
	CHECK(Superset(Created(PredOp::GT, t), Berlin) == R"(created >= "2026-01-05 10:30")");
	CHECK(Superset(Created(PredOp::LT, t), Berlin) == R"(created <= "2026-01-05 10:31")");
	CHECK(Superset(Created(PredOp::LE, "2026-01-05T09:30:00Z"), Berlin) == R"(created <= "2026-01-05 10:30")");
	CHECK(Superset(Created(PredOp::EQ, t), Berlin) ==
	      R"((created >= "2026-01-05 10:30" AND created <= "2026-01-05 10:31"))");
	CHECK(Superset(P("customfield_10023", FieldKind::TIMESTAMP, FieldPart::VALUE, PredOp::GE, {t}), Berlin) ==
	      R"(cf[10023] >= "2026-01-05 10:30")");
	CHECK(Superset(P("resolutiondate", FieldKind::TIMESTAMP, FieldPart::VALUE, PredOp::GE, {t}), Berlin) ==
	      R"(resolutiondate >= "2026-01-05 10:30")");
	CHECK(Refused(Created(PredOp::IN, t)));
	CHECK(Refused(Created(PredOp::NOT_IN, t)));
	CHECK_FALSE(Translate(Created(PredOp::GE, t), SiteFacts()).check); // we wrote the time ourselves
	CHECK(Refused(Created(PredOp::GE, "infinity")));
	CHECK(Refused(Created(PredOp::GE, "1899-12-31T00:00:00Z"))); // what Jira's calendar does there is not known
	CHECK(Refused(Created(PredOp::GE, "9999-12-31T23:59:59Z")));
	CHECK(Refused(P("lastViewed", FieldKind::TIMESTAMP, FieldPart::VALUE, PredOp::GE, {t})));
}

TEST_CASE("without the user's time zone every offset is allowed for", "[filter]") {
	CHECK(Superset(Created(PredOp::GE, "2026-01-05T09:30:45Z")) == R"(created >= "2026-01-04 21:30")");
	CHECK(Superset(Created(PredOp::LE, "2026-01-05T09:30:45Z")) == R"(created <= "2026-01-05 23:31")");
	auto unknown = [](int64_t, int &) {
		return false;
	};
	CHECK(Superset(Created(PredOp::GE, "2026-01-05T09:30:45Z"), unknown) == R"(created >= "2026-01-04 21:30")");
	// until January 1972 there were offsets with seconds, which whole minutes cannot say
	CHECK(Superset(Created(PredOp::GE, "1937-01-05T09:30:45Z"), Berlin) == R"(created >= "1937-01-04 21:30")");
}

TEST_CASE("around a clock change both offsets are allowed for", "[filter]") {
	// 2026-10-25 01:00 UTC: 03:00 becomes 02:00 in Berlin, so 02:30 happens twice
	CHECK(Superset(Created(PredOp::GE, "2026-10-25T00:30:00Z"), Berlin) == R"(created >= "2026-10-25 01:30")");
	CHECK(Superset(Created(PredOp::LE, "2026-10-25T01:30:00Z"), Berlin) == R"(created <= "2026-10-25 03:30")");
}

TEST_CASE("dates are widened by a day", "[filter]") {
	auto due = [](PredOp op) {
		return P("duedate", FieldKind::DATE, FieldPart::VALUE, op, {"2026-03-01"});
	};
	CHECK(Superset(due(PredOp::GE)) == R"(duedate >= "2026-02-28")");
	CHECK(Superset(due(PredOp::LT)) == R"(duedate <= "2026-03-02")");
	CHECK(Superset(due(PredOp::EQ)) == R"((duedate >= "2026-02-28" AND duedate <= "2026-03-02"))");
	CHECK(Superset(P("duedate", FieldKind::DATE, FieldPart::VALUE, PredOp::IS_NOT_NULL)) == "duedate IS NOT EMPTY");
	CHECK(Refused(P("duedate", FieldKind::DATE, FieldPart::VALUE, PredOp::EQ, {"soon"})));
	CHECK(Refused(P("duedate", FieldKind::DATE, FieldPart::VALUE, PredOp::GE, {"1500-01-01"})));
	CHECK(Refused(P("duedate", FieldKind::DATE, FieldPart::VALUE, PredOp::IN, {"2026-03-01"})));
}

TEST_CASE("numbers are widened to whole numbers", "[filter]") {
	CHECK(Superset(Points(PredOp::EQ, {"5"})) == R"(cf[10016] = "5")");
	CHECK(Superset(Points(PredOp::EQ, {"5.0"})) == R"(cf[10016] = "5")");
	CHECK(Superset(Points(PredOp::EQ, {"-0.0"})) == R"(cf[10016] = "0")");
	CHECK(Superset(Points(PredOp::GT, {"2.5"})) == R"(cf[10016] >= "2")");
	CHECK(Superset(Points(PredOp::LE, {"-2.5"})) == R"(cf[10016] <= "-2")");
	CHECK(Superset(Points(PredOp::EQ, {"0.1"})) == R"((cf[10016] >= "0" AND cf[10016] <= "1"))");
	CHECK(Superset(Points(PredOp::IN, {"1", "2", "3"})) == R"(cf[10016] IN ("1", "2", "3"))");
	CHECK(Superset(Points(PredOp::IN, {"1", "2.5"})) ==
	      R"((cf[10016] = "1" OR (cf[10016] >= "2" AND cf[10016] <= "3")))");
	CHECK(Refused(Points(PredOp::IN, {"1", "nan"})));
	CHECK(Refused(Points(PredOp::NOT_IN, {"1"})));
	for (auto bad : {"nan", "inf", "-inf", "1e300", "", "5x", " 5", "0x10"}) {
		INFO(bad);
		CHECK(Refused(Points(PredOp::EQ, {bad})));
	}
	// JQL reads timespent = 60 as minutes, the field holds seconds
	CHECK(Refused(P("timespent", FieldKind::NUMBER, FieldPart::VALUE, PredOp::EQ, {"60"})));
}

TEST_CASE("AND keeps what can be sent, OR needs all of it", "[filter]") {
	CHECK(Superset(Group(PredOp::AND, {Label("A"), SUMMARY, Label("B")})) == R"((labels = "A" AND labels = "B"))");
	CHECK(Superset(Group(PredOp::AND, {Label("A"), SUMMARY})) == R"(labels = "A")");
	CHECK(Refused(Group(PredOp::AND, {SUMMARY})));
	CHECK(Refused(Group(PredOp::AND, {})));
	CHECK(Refused(Group(PredOp::OR, {})));
	CHECK(Refused(Group(PredOp::OR, {Label("A"), SUMMARY})));
	CHECK(Superset(Group(PredOp::OR, {Label("A"), Group(PredOp::AND, {Label("B"), SUMMARY})})) ==
	      R"((labels = "A" OR labels = "B"))");
	CHECK(Refused(Pred()));
}

TEST_CASE("a group is checked if one of its terms has to be", "[filter]") {
	const auto open = Category(PredOp::NOT_IN, {"done"}), late = Created(PredOp::GE, "2026-01-05T09:30:00Z");
	for (auto op : {PredOp::AND, PredOp::OR}) {
		CHECK_FALSE(Translate(Group(op, {open, late}), SiteFacts()).check);
		CHECK(Translate(Group(op, {open, Label("A"), late}), SiteFacts()).check);
	}
	CHECK_FALSE(Translate(Group(PredOp::AND, {open, SUMMARY}), SiteFacts()).check);
}

TEST_CASE("a part that finds nothing decides an AND and is left out of an OR", "[filter]") {
	const auto facts = Known();
	const auto hidden = ProjectKey(PredOp::EQ, {"HR"}), seen = ProjectKey(PredOp::EQ, {"SUP"});
	CHECK(FindsNothing(Group(PredOp::AND, {hidden, Label("A")}), facts));
	CHECK(FindsNothing(Group(PredOp::AND, {Label("A"), SUMMARY, hidden}), facts));
	CHECK(FindsNothing(Group(PredOp::OR, {hidden, hidden}), facts));
	CHECK(Superset(Group(PredOp::OR, {hidden, seen}), facts) == "project IN (10000)");
	CHECK(Refused(Group(PredOp::OR, {hidden, SUMMARY}), facts)); // the other part can be true
	CHECK(Refused(Group(PredOp::OR, {SUMMARY, hidden}), facts));
	CHECK(FindsNothing(Group(PredOp::AND, {Group(PredOp::OR, {hidden, hidden}), SUMMARY}), facts));
	CHECK(Superset(Group(PredOp::OR, {Group(PredOp::AND, {hidden, SUMMARY}), seen}), facts) == "project IN (10000)");
}

TEST_CASE("a term is never sent if a fact that it needs is missing", "[filter][property]") {
	struct Need {
		Pred pred;
		std::function<void(SiteFacts &)> forget;
	};
	auto facts = Known();
	facts.empty_resolution = facts.open_sprints = facts.past_sprints = true;
	const auto names = [](SiteFacts &f) {
		f.ids_of = nullptr;
	};
	auto sprint = [](FieldPart part, const std::string &value) {
		return P("customfield_10020", FieldKind::SPRINT_LIST, part, PredOp::HAS_ELEMENT, {value});
	};
	const std::vector<Need> needs {
	    {Status(PredOp::EQ, {"Done"}), names},
	    {P("issuetype", FieldKind::ISSUE_TYPE, FieldPart::NAME, PredOp::EQ, {"Bug"}), names},
	    {P("priority", FieldKind::NAMED, FieldPart::NAME, PredOp::IN, {"High"}), names},
	    {P("resolution", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {"Fixed"}), names},
	    {ProjectKey(PredOp::EQ, {"SUP"}), [](SiteFacts &f) { f.project_id = nullptr; }},
	    {ProjectKey(PredOp::EQ, {"HR"}), [](SiteFacts &f) { f.project_id = nullptr; }},
	    {P("resolution", FieldKind::NAMED, FieldPart::VALUE, PredOp::IS_NULL),
		 [](SiteFacts &f) { f.empty_resolution = false; }},
	    {sprint(FieldPart::ID, "12"), [](SiteFacts &f) { f.past_sprints = false; }},
	    {sprint(FieldPart::STATE, "active"), [](SiteFacts &f) { f.open_sprints = false; }},
	};
	for (auto &need : needs) {
		INFO(need.pred.field_id);
		auto less = facts;
		need.forget(less);
		CHECK(Translate(need.pred, facts).pushed == Pushed::SUPERSET);
		CHECK(Refused(need.pred, less));
		CHECK(Refused(need.pred, SiteFacts()));
		CHECK(Refused(Group(PredOp::OR, {need.pred, Label("A")}), less));
		CHECK(Superset(Group(PredOp::AND, {need.pred, Label("A")}), less) == R"(labels = "A")");
	}
}

TEST_CASE("nothing is exact until a real site has proved it", "[filter]") {
	const std::vector<Pred> sent {Label("Done"), Points(PredOp::EQ, {"5"}),
	                              P("issuekey", FieldKind::ISSUE, FieldPart::ID, PredOp::EQ, {"1"}),
	                              P("assignee", FieldKind::USER, FieldPart::ID, PredOp::IS_NOT_NULL)};
	for (auto &p : sent) {
		CHECK(Translate(p, SiteFacts()).pushed == Pushed::SUPERSET);
	}
	for (auto &p : {Status(PredOp::EQ, {"Done"}), ProjectKey(PredOp::EQ, {"SUP"})}) {
		CHECK(Translate(p, Known()).pushed == Pushed::SUPERSET);
	}
}

TEST_CASE("no value can leave its quotes", "[filter][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	const std::vector<std::string> pieces {"\"", "\\", "'", ")", "(", " OR ", "a", "=", "\n", " ", "ü", "1", ","};
	const std::vector<FieldKind> kinds {
	    FieldKind::NAMED,       FieldKind::OPTION,    FieldKind::USER,    FieldKind::ISSUE,      FieldKind::DATE,
	    FieldKind::TIMESTAMP,   FieldKind::NUMBER,    FieldKind::PROJECT, FieldKind::TEXT,       FieldKind::NAMED_LIST,
	    FieldKind::OPTION_LIST, FieldKind::TEXT_LIST, FieldKind::STATUS,  FieldKind::SPRINT_LIST};
	for (int i = 0; i < FuzzRounds(20000); i++) {
		auto part = rng.Pick(std::vector<FieldPart> {FieldPart::VALUE, FieldPart::ID, FieldPart::KEY, FieldPart::NAME});
		auto op = rng.Pick(std::vector<PredOp> {PredOp::EQ, PredOp::IN, PredOp::GE, PredOp::HAS_ELEMENT});
		auto field =
		    rng.Pick(std::vector<std::string> {"status", "customfield_1", "issuekey", "fixVersions", "labels"});
		auto value = rng.Text(pieces, 8);
		auto t = Translate(P(field, rng.Pick(kinds), part, op, {value}), SiteFacts());
		if (t.pushed == Pushed::REFUSED) {
			continue;
		}
		std::string quoted;
		REQUIRE(QuoteJql(value, quoted));
		auto at = t.jql.find(quoted); // the whole value stands inside one literal
		INFO(t.jql);
		REQUIRE((at != std::string::npos || value.find_first_not_of("0123456789") == std::string::npos));
		REQUIRE(SplitJql(t.jql).error.empty());
	}
}

TEST_CASE("time bounds never cut off a matching instant", "[filter][property]") {
	// oracle: Jira compares the instant of the literal in the user's zone, taking either offset where a time is
	// ambiguous
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(5000); i++) {
		const int64_t change = rng.Pick(std::vector<int64_t> {1774746000, 1792890000});
		const int64_t bound = change + rng.Int(-30000, 30000);
		std::string text;
		REQUIRE(FormatTimestamp(bound * 1000000, text));
		auto jql = Superset(Created(PredOp::GE, text), Berlin);
		int64_t wall;
		auto literal = jql.substr(jql.find('"') + 1, 16);
		literal[10] = 'T';
		REQUIRE(ParseTimestamp(literal + ":00Z", wall));
		for (int offset : {60, 120}) {
			const int64_t instant = wall / 1000000 - offset * 60;
			int real;
			Berlin(instant, real);
			if (real == offset) { // this reading of the literal exists
				REQUIRE(instant <= bound);
			}
		}
	}
}

TEST_CASE("a category as on the screen is a mistake, with the right SQL", "[filter]") {
	const std::string start = "issues.status.category is 'new', 'indeterminate' or 'done', not ";
	auto mistake = [](const Pred &p) {
		return FindMistake(p, "status");
	};
	CHECK(mistake(Category(PredOp::NOT_IN, {"Done"})) == start + "'Done'. Write status.category <> 'done'");
	CHECK(mistake(Category(PredOp::EQ, {"In Progress"})) ==
	      start + "'In Progress'. Write status.category = 'indeterminate'");
	CHECK(mistake(Category(PredOp::EQ, {"To Do"})) == start + "'To Do'. Write status.category = 'new'");
	CHECK(mistake(Category(PredOp::EQ, {"TO DO"})) == start + "'TO DO'. Write status.category = 'new'");
	CHECK(mistake(Category(PredOp::EQ, {"New"})) == start + "'New'. Write status.category = 'new'");
	CHECK(mistake(Category(PredOp::IN, {"new", "In Progress"})) ==
	      start + "'In Progress'. Write status.category IN ('new', 'indeterminate')");
	CHECK(mistake(Category(PredOp::NOT_IN, {"Done", "To Do", "done"})) ==
	      start + "'Done'. Write status.category NOT IN ('done', 'new')");
	// other words have no better one
	CHECK(mistake(Category(PredOp::EQ, {"Fertig"})) == start + "'Fertig'");
	CHECK(mistake(Category(PredOp::EQ, {""})) == start + "''");
	CHECK(mistake(Category(PredOp::IN, {"Done", "Fertig"})) == start + "'Done'");
}

TEST_CASE("mistakes are found inside AND and OR, and nowhere else", "[filter]") {
	const auto wrong = Category(PredOp::EQ, {"Done"});
	for (auto op : {PredOp::AND, PredOp::OR}) {
		CHECK(FindMistake(Group(op, {SUMMARY, Group(PredOp::OR, {Label("Done"), wrong})}), "status") ==
		      FindMistake(wrong, "status"));
		CHECK(FindMistake(Group(op, {SUMMARY, Category(PredOp::EQ, {"done"})}), "status").empty());
		CHECK(FindMistake(Group(op, {}), "status").empty());
	}
	for (auto &right : {"new", "indeterminate", "done", "undefined"}) { // a status can be without a category
		CHECK(FindMistake(Category(PredOp::EQ, {right}), "status").empty());
	}
	CHECK(FindMistake(Status(PredOp::EQ, {"Done"}), "status").empty());
	CHECK(FindMistake(Category(PredOp::IS_NULL, {}), "status").empty());
	CHECK(FindMistake(Category(PredOp::GT, {"Done"}), "status").empty());
	CHECK(FindMistake(P("customfield_1", FieldKind::OPTION, FieldPart::NAME, PredOp::EQ, {"Done"}), "x").empty());
	CHECK(FindMistake(Pred(), "status").empty());
}
