#include <catch2/catch_test_macros.hpp>
#include "jira_filter.hpp"
#include "jira_jql.hpp"
#include "jira_time.hpp"
#include "random_input.hpp"

#include <cmath>
#include <functional>
#include <map>
#include <set>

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
	const auto facts = Known(); // the lists tell whether an id is also a name
	auto id = [](const std::string &field, FieldKind kind, PredOp op, std::vector<std::string> ids) {
		return P(field, kind, FieldPart::ID, op, std::move(ids));
	};
	CHECK(Superset(id("status", FieldKind::STATUS, PredOp::EQ, {"10001"}), facts) == "status IN (10001)");
	CHECK(Superset(id("issuetype", FieldKind::ISSUE_TYPE, PredOp::IN, {"1", "2"}), facts) == "issuetype IN (1, 2)");
	CHECK(Superset(id("priority", FieldKind::NAMED, PredOp::EQ, {"2"}), facts) == "priority IN (2)");
	CHECK(Superset(id("resolution", FieldKind::NAMED, PredOp::EQ, {"10200"}), facts) == "resolution IN (10200)");
	// nobody has said that this id exists
	CHECK(Translate(id("status", FieldKind::STATUS, PredOp::EQ, {"10001"}), facts).check);
	CHECK(Refused(id("priority", FieldKind::NAMED, PredOp::EQ, {"4"}), facts)); // the name of another one
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::IN, {"1", "x"}), facts));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::EQ, {"01"}), facts));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::NOT_IN, {"1"}), facts));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::GT, {"1"}), facts));
	CHECK(Refused(id("status", FieldKind::STATUS, PredOp::EQ, {"10001"})));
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
	    {P("status", FieldKind::STATUS, FieldPart::ID, PredOp::EQ, {"10001"}), names},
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
		return FindMistake(p, "issues.status.category");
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
		CHECK(FindMistake(Group(op, {SUMMARY, Group(PredOp::OR, {Label("Done"), wrong})}), "issues.status.category") ==
		      FindMistake(wrong, "issues.status.category"));
		CHECK(FindMistake(Group(op, {SUMMARY, Category(PredOp::EQ, {"done"})}), "issues.status.category").empty());
		CHECK(FindMistake(Group(op, {}), "issues.status.category").empty());
	}
	for (auto &right : {"new", "indeterminate", "done", "undefined"}) { // a status can be without a category
		CHECK(FindMistake(Category(PredOp::EQ, {right}), "issues.status.category").empty());
	}
	CHECK(FindMistake(Status(PredOp::EQ, {"Done"}), "issues.status.category").empty());
	CHECK(FindMistake(Category(PredOp::IS_NULL, {}), "issues.status.category").empty());
	CHECK(FindMistake(Category(PredOp::GT, {"Done"}), "issues.status.category").empty());
	CHECK(FindMistake(P("customfield_1", FieldKind::OPTION, FieldPart::NAME, PredOp::EQ, {"Done"}), "issues.x.category").empty());
	CHECK(FindMistake(Pred(), "issues.status.category").empty());
}

TEST_CASE("the column of a mistake is named as the caller names it", "[filter]") {
	CHECK(FindMistake(Category(PredOp::NOT_IN, {"Done"}), "statuses.category") ==
	      "statuses.category is 'new', 'indeterminate' or 'done', not 'Done'. Write category <> 'done'");
	CHECK(FindMistake(Category(PredOp::EQ, {"Closed"}), "statuses.category") ==
	      "statuses.category is 'new', 'indeterminate' or 'done', not 'Closed'");
}

// The main property: the JQL of any filter finds every issue that SQL keeps. Below are a few issues, SQL's own rules
// for them, and a small JQL that behaves as docs/assumptions.md says. Where Jira's behaviour is not known, it takes the
// reading that finds fewer issues.
namespace {

using Values = std::vector<std::string>; //!< of a single value: one, or none for NULL

struct Issue {
	std::map<std::string, Values> cells; //!< by field and part, as DuckDB shows them
	bool hidden_parent = false;
};

struct Column {
	std::string field;
	FieldKind kind;
	FieldPart part;
	std::string cell;
	Values constants;
};

struct ListEntry {
	std::string id, name, category;
	bool listed; //!< false: only issues show it
};

const std::vector<ListEntry> STATUSES {{"3", "In Progress", "indeterminate", true},
                                       {"10001", "Done", "done", true},
                                       {"10002", "Done", "new", true},
                                       {"10003", "done", "done", true},
                                       {"10004", "3", "new", true},
                                       {"10005", "Limbo", "undefined", true},
                                       {"10006", "Odd", "", true},
                                       {"10007", "Ghost", "done", false},
                                       {"10008", "Empty", "new", true}};
const std::vector<ListEntry> PRIORITIES {{"1", "High", "", true}, {"2", "1", "", true}, {"4", "Low", "", true}};
const std::vector<ListEntry> RESOLUTIONS {{"10200", "Fixed", "", true}, {"10201", "Unresolved", "", true}};
const std::map<std::string, std::string> PROJECT_IDS {{"SUP", "10000"}, {"DEV", "10001"}, {"NULL", "10002"}};
const std::map<std::string, std::string> SPRINT_STATES {{"11", "closed"}, {"12", "active"}, {"13", "future"}};
const Values OPTIONS {"Gold", "gold", "Gold \"Plus\"", "10030", "Empty", " Silver", "a) OR (b"};

const std::vector<ListEntry> *ListOf(const std::string &field) {
	return field == "status"       ? &STATUSES
	       : field == "priority"   ? &PRIORITIES
	       : field == "resolution" ? &RESOLUTIONS
	                               : nullptr;
}

Values Pluck(const std::vector<ListEntry> &list, std::string ListEntry::*member) {
	Values out {"Nope", "99999"};
	for (auto &entry : list) {
		out.push_back(entry.*member);
	}
	return out;
}

const std::vector<Column> &Columns() {
	using K = FieldKind;
	using F = FieldPart;
	const Values categories {"new", "indeterminate", "done", "undefined"};
	// around minutes, and around both clock changes of Berlin
	const Values times {"2026-01-05T09:30:45.123+0000", "2026-01-05T09:30:00.000+0000", "2026-01-05T09:31:00.000+0000",
	                    "2026-10-25T00:30:10.000+0000", "2026-10-25T01:30:20.000+0000", "2026-10-25T01:00:00.000+0000",
	                    "2026-03-29T00:59:59.999+0000", "2026-03-29T01:00:00.000+0000"};
	static const std::vector<Column> columns {
	    {"status", K::STATUS, F::ID, "status", Pluck(STATUSES, &ListEntry::id)},
	    {"status", K::STATUS, F::NAME, "status.name", Pluck(STATUSES, &ListEntry::name)},
	    {"status", K::STATUS, F::CATEGORY, "status.category", categories},
	    {"priority", K::NAMED, F::ID, "priority", Pluck(PRIORITIES, &ListEntry::id)},
	    {"priority", K::NAMED, F::NAME, "priority.name", Pluck(PRIORITIES, &ListEntry::name)},
	    {"resolution", K::NAMED, F::VALUE, "resolution", {}},
	    {"resolution", K::NAMED, F::NAME, "resolution.name", Pluck(RESOLUTIONS, &ListEntry::name)},
	    {"project", K::PROJECT, F::KEY, "project.key", {"SUP", "DEV", "NULL", "HR", "sup"}},
	    {"project", K::PROJECT, F::ID, "project", {"10000", "10001", "10002", "10009"}},
	    {"issuekey", K::ISSUE, F::ID, "id", {"101", "102", "103", "999"}},
	    {"issuekey", K::ISSUE, F::KEY, "key", {"SUP-1", "SUP-2", "SUP-3", "SUP-99", "sup-1"}},
	    {"parent", K::ISSUE, F::ID, "parent", {"101", "102", "901", "999"}},
	    {"parent", K::ISSUE, F::KEY, "parent.key", {"SUP-1", "SUP-2", "HR-1", "SUP-99"}},
	    {"assignee", K::USER, F::ID, "assignee", {"a-1", "b:2", "nobody"}},
	    {"assignee", K::USER, F::NAME, "assignee.name", {"Mara", "Jon"}},
	    {"labels", K::TEXT_LIST, F::VALUE, "labels", {"leak", "Leak", "2026", "NULL", "leak ", "a\"b\\", "none"}},
	    {"components", K::NAMED_LIST, F::NAME, "components.name", {"API", "api", "77", "Pump", "none"}},
	    {"customfield_30", K::OPTION, F::NAME, "customfield_30.name", OPTIONS},
	    {"customfield_31", K::OPTION_LIST, F::NAME, "customfield_31.name", OPTIONS},
	    {"customfield_20", K::SPRINT_LIST, F::ID, "customfield_20", {"11", "12", "13", "99"}},
	    {"customfield_20", K::SPRINT_LIST, F::STATE, "customfield_20.state", {"active", "closed", "future", "x"}},
	    {"customfield_16", K::NUMBER, F::VALUE, "customfield_16", {"0.0", "-0.5", "0.1", "1", "2.5", "-3", "1e300"}},
	    {"duedate", K::DATE, F::VALUE, "duedate", {"2026-02-28", "2026-03-01", "2026-03-02", "1500-01-01"}},
	    {"created", K::TIMESTAMP, F::VALUE, "created", times},
	    {"resolutiondate", K::TIMESTAMP, F::VALUE, "resolutiondate", times},
	    {"summary", K::TEXT, F::VALUE, "summary", {"x", "Pump"}},
	};
	return columns;
}

bool IsListKind(FieldKind kind) {
	return kind == FieldKind::TEXT_LIST || kind == FieldKind::NAMED_LIST || kind == FieldKind::OPTION_LIST ||
	       kind == FieldKind::SPRINT_LIST;
}

Issue RandomIssue(Rng &rng, int number) {
	Issue issue;
	auto &c = issue.cells;
	const auto maybe = [&](const Values &values) {
		return rng.Int(0, 3) == 0 ? Values() : Values {rng.Pick(values)};
	};
	const auto some = [&](const Values &values) {
		Values out;
		for (int n = rng.Int(0, 2); n > 0; n--) {
			out.push_back(rng.Pick(values));
		}
		return out;
	};
	const auto entry = [&](const std::string &field, bool always) {
		if (!always && rng.Int(0, 2) == 0) {
			return;
		}
		auto &e = rng.Pick(*ListOf(field));
		c[field] = {e.id};
		c[field + ".name"] = {e.name};
		c[field + ".category"] = e.category.empty() ? Values() : Values {e.category};
	};
	c["id"] = {std::to_string(100 + number)};
	c["key"] = {"SUP-" + std::to_string(number)};
	entry("status", true);
	entry("priority", false);
	entry("resolution", false);
	auto project = std::next(PROJECT_IDS.begin(), rng.Int(0, 2));
	c["project"] = {project->second};
	c["project.key"] = {project->first};
	const int parent = rng.Int(0, 3); // 3: an issue of a project that the user cannot see
	if (parent > 0) {
		issue.hidden_parent = parent == 3;
		c["parent"] = {issue.hidden_parent ? "901" : std::to_string(100 + parent)};
		c["parent.key"] = {issue.hidden_parent ? "HR-1" : "SUP-" + std::to_string(parent)};
	}
	const int assignee = rng.Int(0, 2);
	if (assignee > 0) {
		c["assignee"] = {assignee == 1 ? "a-1" : "b:2"};
		c["assignee.name"] = {assignee == 1 ? "Mara" : "Jon"};
	}
	c["labels"] = some({"leak", "Leak", "2026", "NULL", "leak ", "a\"b\\"});
	c["components.name"] = some({"API", "api", "77", "Pump"});
	c["customfield_30.name"] = maybe(OPTIONS);
	c["customfield_31.name"] = some(OPTIONS);
	c["customfield_20"] = some({"11", "12", "13"});
	for (auto &sprint : c["customfield_20"]) {
		c["customfield_20.state"].push_back(SPRINT_STATES.at(sprint));
	}
	c["customfield_16"] = maybe({"0", "-0.5", "0.1", "1", "2", "2.5", "3", "-3"});
	c["duedate"] = maybe({"2026-02-27", "2026-02-28", "2026-03-01", "2026-03-02", "2026-03-03"});
	for (auto &column : Columns()) {
		if (column.kind == FieldKind::TIMESTAMP) {
			int64_t micros;
			REQUIRE(ParseTimestamp(rng.Pick(column.constants), micros));
			micros += rng.Pick(std::vector<int64_t> {0, 0, 1000, -1000, 59000000, -3600000000, 3600000000});
			std::string text;
			REQUIRE(FormatTimestamp(micros, text));
			c[column.cell] = column.field == "created" || rng.Int(0, 2) > 0 ? Values {text} : Values();
		}
	}
	c["summary"] = maybe({"x", "Pump"});
	return issue;
}

Values Cell(const Issue &issue, const std::string &cell) {
	auto found = issue.cells.find(cell);
	return found == issue.cells.end() ? Values() : found->second;
}

//! A number that orders dates, times and numbers as DuckDB does.
double Ordinal(FieldKind kind, const std::string &text) {
	int64_t micros;
	int32_t days;
	if (kind == FieldKind::TIMESTAMP) {
		REQUIRE(ParseTimestamp(text, micros));
		return static_cast<double>(micros);
	}
	if (kind == FieldKind::DATE) {
		REQUIRE(ParseDate(text, days));
		return days;
	}
	return std::stod(text);
}

enum class Truth { NO, UNKNOWN, YES };

Truth Not(Truth t) {
	return t == Truth::UNKNOWN ? t : t == Truth::YES ? Truth::NO : Truth::YES;
}

//! A predicate as its user wrote it.
struct Sql {
	enum Op { EQ, NE, LT, LE, GT, GE, IN, NOT_IN, IS_NULL, IS_NOT_NULL, CONTAINS, STRANGE, AND, OR, NOT };
	Op op;
	const Column *column = nullptr;
	Values constants;
	bool null_in_list = false;
	std::vector<Sql> children;
};

Truth Compare(const Sql &sql, const std::string &left, const std::string &right) {
	const auto kind = sql.column->kind;
	int order = left.compare(right);
	if (kind == FieldKind::NUMBER || kind == FieldKind::DATE || kind == FieldKind::TIMESTAMP) {
		const double a = Ordinal(kind, left), b = Ordinal(kind, right);
		order = a < b ? -1 : a > b ? 1 : 0;
	}
	bool yes = order == 0;
	switch (sql.op) {
	case Sql::NE:
		yes = order != 0;
		break;
	case Sql::LT:
		yes = order < 0;
		break;
	case Sql::LE:
		yes = order <= 0;
		break;
	case Sql::GT:
		yes = order > 0;
		break;
	case Sql::GE:
		yes = order >= 0;
		break;
	default:
		break;
	}
	return yes ? Truth::YES : Truth::NO;
}

Truth Evaluate(const Sql &sql, const Issue &issue) {
	if (sql.op == Sql::NOT) {
		return Not(Evaluate(sql.children[0], issue));
	}
	if (sql.op == Sql::AND || sql.op == Sql::OR) {
		auto result = sql.op == Sql::AND ? Truth::YES : Truth::NO;
		for (auto &child : sql.children) {
			const auto truth = Evaluate(child, issue);
			result = sql.op == Sql::AND ? std::min(result, truth) : std::max(result, truth);
		}
		return result;
	}
	if (sql.op == Sql::STRANGE) { // any function of the row
		return static_cast<Truth>((std::stoi(Cell(issue, "id")[0]) + std::stoi(sql.constants[0])) % 3);
	}
	const auto cell = Cell(issue, sql.column->cell);
	if (sql.op == Sql::IS_NULL || sql.op == Sql::IS_NOT_NULL) {
		return cell.empty() == (sql.op == Sql::IS_NULL) ? Truth::YES : Truth::NO;
	}
	if (sql.op == Sql::CONTAINS) {
		return std::find(cell.begin(), cell.end(), sql.constants[0]) != cell.end() ? Truth::YES : Truth::NO;
	}
	if (cell.empty()) {
		return Truth::UNKNOWN;
	}
	if (sql.op != Sql::IN && sql.op != Sql::NOT_IN) {
		return Compare(sql, cell[0], sql.constants[0]);
	}
	auto found = sql.null_in_list ? Truth::UNKNOWN : Truth::NO;
	for (auto &constant : sql.constants) {
		found = std::max(found, Compare(sql, cell[0], constant));
	}
	return sql.op == Sql::IN ? found : Not(found);
}

Sql RandomSql(Rng &rng, int depth) {
	Sql sql;
	const int shape = rng.Int(0, depth > 0 ? 9 : 5);
	if (shape >= 6) {
		sql.op = shape == 6 ? Sql::NOT : shape == 7 ? Sql::AND : Sql::OR;
		for (int n = sql.op == Sql::NOT ? 1 : rng.Int(2, 3); n > 0; n--) {
			sql.children.push_back(RandomSql(rng, depth - 1));
		}
		return sql;
	}
	if (rng.Int(0, 14) == 0) {
		sql.op = Sql::STRANGE;
		sql.constants = {std::to_string(rng.Int(0, 2))};
		return sql;
	}
	sql.column = &rng.Pick(Columns());
	auto &constants = sql.column->constants;
	if (IsListKind(sql.column->kind)) { // a NULL test on a list is error 9
		sql.op = Sql::CONTAINS;
		sql.constants = {rng.Pick(constants)};
		return sql;
	}
	sql.op = constants.empty() ? rng.Pick(std::vector<Sql::Op> {Sql::IS_NULL, Sql::IS_NOT_NULL})
	                           : static_cast<Sql::Op>(rng.Int(Sql::EQ, Sql::IS_NOT_NULL));
	const bool several = sql.op == Sql::IN || sql.op == Sql::NOT_IN;
	if (sql.op != Sql::IS_NULL && sql.op != Sql::IS_NOT_NULL) {
		for (int n = several ? rng.Int(1, 3) : 1; n > 0; n--) {
			sql.constants.push_back(rng.Pick(constants));
		}
	}
	sql.null_in_list = several && rng.Int(0, 5) == 0;
	return sql;
}

//! What package 2B makes of it: NOT moves down to the comparisons, as DuckDB does it.
Pred ToPred(const Sql &sql, bool negated = false) {
	if (sql.op == Sql::NOT) {
		return ToPred(sql.children[0], !negated);
	}
	if (sql.op == Sql::AND || sql.op == Sql::OR) {
		std::vector<Pred> children;
		for (auto &child : sql.children) {
			children.push_back(ToPred(child, negated));
		}
		return Group((sql.op == Sql::AND) != negated ? PredOp::AND : PredOp::OR, std::move(children));
	}
	static const std::map<Sql::Op, std::pair<PredOp, PredOp>> ops {
	    {Sql::EQ, {PredOp::EQ, PredOp::NOT_IN}},
	    {Sql::NE, {PredOp::NOT_IN, PredOp::EQ}},
	    {Sql::LT, {PredOp::LT, PredOp::GE}},
	    {Sql::LE, {PredOp::LE, PredOp::GT}},
	    {Sql::GT, {PredOp::GT, PredOp::LE}},
	    {Sql::GE, {PredOp::GE, PredOp::LT}},
	    {Sql::IN, {PredOp::IN, PredOp::NOT_IN}},
	    {Sql::NOT_IN, {PredOp::NOT_IN, PredOp::IN}},
	    {Sql::IS_NULL, {PredOp::IS_NULL, PredOp::IS_NOT_NULL}},
	    {Sql::IS_NOT_NULL, {PredOp::IS_NOT_NULL, PredOp::IS_NULL}},
	    {Sql::CONTAINS, {PredOp::HAS_ELEMENT, PredOp::OTHER}},
	    {Sql::STRANGE, {PredOp::OTHER, PredOp::OTHER}}};
	const auto op = negated ? ops.at(sql.op).second : ops.at(sql.op).first;
	if (op == PredOp::OTHER) {
		return Pred();
	}
	return P(sql.column->field, sql.column->kind, sql.column->part, op, sql.constants); // a NULL is left out
}

//! How a site behaves where the assumptions leave it open.
struct Habits {
	int date_shift;      //!< days by which its dates are off
	bool cut_to_minutes; //!< the stored time loses its seconds before it is compared
	bool later_reading;  //!< of a time that a clock change makes ambiguous
};

//! The part of JQL that Translate writes.
class Jql {
public:
	Jql(const std::string &text, const Issue &issue, const Habits &habits) : text(text), issue(issue), habits(habits) {
	}

	bool Finds() {
		const bool found = Or();
		REQUIRE(pos == text.size());
		return found && !malformed;
	}
	//! What /jql/parse would say, after Finds.
	bool complaint = false;

private:
	struct Literal {
		std::string value;
		bool quoted;
	};

	bool Take(const std::string &token) {
		if (text.compare(pos, token.size(), token) != 0) {
			return false;
		}
		pos += token.size();
		return true;
	}
	bool Or() {
		bool found = And();
		while (Take(" OR ")) {
			found = And() || found;
		}
		return found;
	}
	bool And() {
		bool found = Term();
		while (Take(" AND ")) {
			found = Term() && found;
		}
		return found;
	}
	bool Term() {
		if (Take("(")) {
			const bool found = Or();
			REQUIRE(Take(")"));
			return found;
		}
		const auto end = text.find(' ', pos);
		REQUIRE(end != std::string::npos);
		const auto clause = text.substr(pos, end - pos);
		pos = end;
		if (Take(" IS NOT EMPTY")) {
			return !Cell(issue, CellOf(clause)).empty();
		}
		if (Take(" IS EMPTY")) {
			return Cell(issue, CellOf(clause)).empty();
		}
		if (Take(" IN openSprints()")) {
			REQUIRE(clause == "sprint");
			const auto states = Cell(issue, "customfield_20.state");
			return std::find(states.begin(), states.end(), "active") != states.end();
		}
		if (Take(" IN (")) {
			std::vector<Literal> values;
			do {
				values.push_back(Value());
			} while (Take(", "));
			REQUIRE(Take(")"));
			return AnyOf(clause, values);
		}
		for (std::string op : {">=", "<=", "="}) {
			if (Take(" " + op + " ")) {
				const auto value = Value();
				return op == "=" && !IsTime(clause) ? AnyOf(clause, {value}) : Ordered(clause, op, value);
			}
		}
		FAIL("not the JQL of Translate: " << text);
		return false;
	}
	Literal Value() {
		Literal literal {"", Take("\"")};
		if (!literal.quoted) {
			while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
				literal.value += text[pos++];
			}
			REQUIRE_FALSE(literal.value.empty());
			return literal;
		}
		while (!Take("\"")) {
			REQUIRE(pos < text.size());
			pos += text[pos] == '\\';
			literal.value += text[pos++];
		}
		return literal;
	}

	static std::string CellOf(const std::string &clause) {
		static const std::map<std::string, std::string> cells {{"issuekey", "id"},
		                                                       {"component", "components.name"},
		                                                       {"cf[30]", "customfield_30.name"},
		                                                       {"cf[31]", "customfield_31.name"},
		                                                       {"cf[16]", "customfield_16"},
		                                                       {"sprint", "customfield_20"}};
		auto cell = cells.find(clause);
		return cell == cells.end() ? clause : cell->second;
	}
	static bool IsTime(const std::string &clause) {
		return clause == "created" || clause == "resolutiondate" || clause == "duedate";
	}
	static std::string Low(std::string s) { // of a text, without the blanks at its ends
		const auto from = s.find_first_not_of(' ');
		s = from == std::string::npos ? "" : s.substr(from, s.find_last_not_of(' ') - from + 1);
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
		return s;
	}

	//! One value that Jira does not know is a complaint and finds nothing (J-6), except an issue beside a known one.
	bool AnyOf(const std::string &clause, const std::vector<Literal> &values) {
		bool found = false, known_issue = false, unknown_issue = false;
		for (auto &literal : values) {
			const auto low = Low(literal.value);
			if (low == "empty" || low == "null" || (clause == "resolution" && low == "unresolved")) {
				found = found || Cell(issue, CellOf(clause)).empty();
				continue;
			}
			if (clause == "issuekey" || clause == "parent") {
				const bool known =
				    low == "101" || low == "102" || low == "103" || low == "sup-1" || low == "sup-2" || low == "sup-3";
				(known ? known_issue : unknown_issue) = true;
				found =
				    found ||
				    (known && (Holds(CellOf(clause), low) || Holds(clause == "parent" ? "parent.key" : "key", low)));
				continue;
			}
			found = OneOf(clause, literal, low) || found;
		}
		complaint = complaint || (unknown_issue && !known_issue);
		return found;
	}
	bool Holds(const std::string &cell, const std::string &low) const {
		const auto values = Cell(issue, cell);
		return std::any_of(values.begin(), values.end(), [&](const std::string &v) { return Low(v) == low; });
	}
	bool OneOf(const std::string &clause, const Literal &literal, const std::string &low) {
		if (auto list = ListOf(clause)) { // a name wins over an id
			Values ids;
			for (auto &entry : *list) {
				if (Low(entry.name) == low) {
					ids.push_back(entry.id);
				}
			}
			if (ids.empty() &&
			    std::any_of(list->begin(), list->end(), [&](const ListEntry &e) { return e.id == low && e.listed; })) {
				ids.push_back(low);
			}
			complaint = complaint || ids.empty();
			return std::any_of(ids.begin(), ids.end(), [&](const std::string &id) { return Holds(clause, id); });
		}
		if (clause == "statusCategory") {
			static const std::map<std::string, std::string> keys {
			    {"1", "undefined"}, {"2", "new"}, {"3", "done"}, {"4", "indeterminate"}};
			return Holds("status.category", keys.at(low));
		}
		if (clause == "project") {
			complaint = complaint || low == "10009";
			return Holds("project", low);
		}
		if (clause == "sprint") {
			complaint = complaint || SPRINT_STATES.count(low) == 0;
			return Holds("customfield_20", low);
		}
		if (clause == "cf[16]") {
			return Ordered(clause, "=", literal);
		}
		if (clause == "component" || clause == "cf[30]" || clause == "cf[31]") {
			if (low.find_first_not_of("0123456789") == std::string::npos) {
				return false; // read as the id of another entry, which no issue here has
			}
			const Values all = clause == "component" ? Values {"API", "Pump"} : OPTIONS;
			const bool known = std::any_of(all.begin(), all.end(), [&](const std::string &v) { return Low(v) == low; });
			complaint = complaint || !known;
			return known && Holds(CellOf(clause), low);
		}
		REQUIRE((clause == "labels" || clause == "assignee")); // never a complaint
		if (clause == "labels") {                              // the stored label keeps its blanks
			const auto labels = Cell(issue, "labels");
			return std::any_of(labels.begin(), labels.end(), [&](std::string label) {
				std::transform(label.begin(), label.end(), label.begin(),
				               [](unsigned char c) { return std::tolower(c); });
				return label == low;
			});
		}
		return Holds(clause, low);
	}

	bool Ordered(const std::string &clause, const std::string &op, const Literal &literal) {
		REQUIRE(literal.quoted);
		const auto cell = Cell(issue, CellOf(clause));
		double bound, value = 0;
		if (clause == "duedate") {
			bound = Ordinal(FieldKind::DATE, literal.value);
			value = cell.empty() ? 0 : Ordinal(FieldKind::DATE, cell[0]) + habits.date_shift;
		} else if (IsTime(clause)) {
			bound = Instant(literal.value);
			value = cell.empty() ? 0 : std::floor(Ordinal(FieldKind::TIMESTAMP, cell[0]) / 1000000);
			value = habits.cut_to_minutes ? std::floor(value / 60) * 60 : value;
		} else {
			malformed = malformed || literal.value.find_first_not_of("-0123456789") != std::string::npos;
			bound = malformed ? 0 : std::stod(literal.value);
			value = cell.empty() ? 0 : std::stod(cell[0]);
		}
		return !cell.empty() && (op == ">=" ? value >= bound : op == "<=" ? value <= bound : value == bound);
	}
	//! A wall clock time in Berlin as seconds since 1970. One that a clock change skips runs on by the old offset.
	double Instant(std::string wall) const {
		REQUIRE(wall.size() == 16);
		wall[10] = 'T';
		int64_t micros;
		REQUIRE(ParseTimestamp(wall + ":00Z", micros));
		std::vector<int64_t> readings;
		for (int offset : {120, 60}) {
			const int64_t instant = micros / 1000000 - offset * 60;
			int real;
			Berlin(instant, real);
			if (real == offset) {
				readings.push_back(instant);
			}
		}
		if (readings.empty()) {
			return static_cast<double>(micros / 1000000 - 60 * 60);
		}
		return static_cast<double>(habits.later_reading ? readings.back() : readings.front());
	}

	std::string text;
	const Issue &issue;
	const Habits &habits;
	size_t pos = 0;
	bool malformed = false;
};

//! What is known about this site; now and then a part of it is not.
SiteFacts RandomFacts(Rng &rng) {
	const auto known = [&] {
		return rng.Int(0, 5) > 0;
	};
	SiteFacts facts;
	if (known()) {
		facts.offset_at = Berlin;
	}
	if (known()) {
		facts.ids_of = [](const std::string &field, const std::string &name, std::vector<std::string> &ids) {
			ids.clear();
			for (auto &entry : *ListOf(field)) {
				if (entry.listed && entry.name == name) {
					ids.push_back(entry.id);
				}
			}
			return !ids.empty();
		};
	}
	if (known()) {
		facts.project_id = [](const std::string &key, std::string &id) {
			auto found = PROJECT_IDS.find(key);
			id = found == PROJECT_IDS.end() ? "" : found->second;
			return !id.empty();
		};
	}
	facts.empty_resolution = known();
	facts.open_sprints = known();
	facts.past_sprints = known();
	return facts;
}

} // namespace

TEST_CASE("the JQL of a filter finds every issue that SQL keeps", "[filter][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	int sent = 0, kept = 0, narrowed = 0;
	std::set<std::string> used; // columns that were sent alone
	for (int round = 0; round < FuzzRounds(20000); round++) {
		const auto sql = RandomSql(rng, 2);
		const auto translated = Translate(ToPred(sql), RandomFacts(rng));
		if (translated.pushed == Pushed::REFUSED) {
			continue;
		}
		const Habits habits {rng.Int(-1, 1), rng.Int(0, 1) == 1, rng.Int(0, 1) == 1};
		INFO("round " << round << ": " << (translated.nothing ? "nothing" : translated.jql));
		bool refused_by_jira = false;
		for (int number = 1; number <= 12; number++) {
			const auto issue = RandomIssue(rng, number);
			bool found = false;
			if (!translated.nothing) {
				Jql jql(translated.jql, issue, habits);
				found = jql.Finds();
				if (translated.check && jql.complaint) {
					refused_by_jira = true; // /jql/parse complains, so it is not sent
					break;
				}
			}
			narrowed += !found;
			if (Evaluate(sql, issue) == Truth::YES) {
				INFO("issue " << number);
				kept++;
				REQUIRE(found);
			}
		}
		if (!refused_by_jira) {
			sent++;
			if (sql.column) {
				used.insert(sql.column->cell);
			}
		}
	}
	// the test has compared something: every column but assignee.name and summary
	CHECK(sent > 3000);
	CHECK(kept > 3000);
	CHECK(narrowed > 3000);
	CHECK(used.size() >= Columns().size() - 2);
}
