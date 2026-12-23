#include <catch2/catch_test_macros.hpp>
#include "jira_filter.hpp"
#include "jira_jql.hpp"
#include "jira_time.hpp"
#include "random_input.hpp"

#include <cmath>
#include <cstdio>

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

Pred Status(const std::string &name) {
	return P("status", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {name});
}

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

//! The JQL of a filter that must be sent as a superset.
std::string Superset(const Pred &p, const UtcOffsetAt &offset_at = nullptr) {
	auto t = Translate(p, At(offset_at));
	CHECK(t.pushed == Pushed::SUPERSET);
	return t.jql;
}

bool Refused(const Pred &p) {
	auto t = Translate(p, SiteFacts());
	return t.pushed == Pushed::REFUSED && t.jql.empty();
}

bool Berlin(int64_t utc_seconds, int &minutes) { // 2026 only
	const bool summer = utc_seconds >= 1774746000 && utc_seconds < 1792890000;
	minutes = summer ? 120 : 60;
	return true;
}

} // namespace

TEST_CASE("names are sent as a superset: Jira ignores case", "[filter]") {
	CHECK(Superset(Status("Done")) == R"(status = "Done")");
	CHECK(Superset(P("issuetype", FieldKind::NAMED, FieldPart::NAME, PredOp::IN, {"Bug", "Story"})) ==
	      R"(issuetype IN ("Bug", "Story"))");
	CHECK(Superset(P("customfield_10020", FieldKind::OPTION, FieldPart::NAME, PredOp::EQ, {"Gold \"Plus\""})) ==
	      R"(cf[10020] = "Gold \"Plus\"")");
}

TEST_CASE("names that JQL reads as something else are not sent", "[filter]") {
	CHECK(Refused(Status("10001"))); // could be an id
	CHECK(Refused(Status("")));
	CHECK(Refused(Status(" Done")));
	CHECK(Refused(Status("Done\t")));
	CHECK(Refused(Status("Empty")));
	CHECK(Refused(Status("NULL")));
	CHECK(Refused(Status(std::string("a\0b", 3))));
	CHECK(Refused(P("resolution", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {"Unresolved"})));
	CHECK(Refused(P("status", FieldKind::NAMED, FieldPart::NAME, PredOp::IN, {"Done", "10001"})));
	CHECK(Refused(P("status", FieldKind::NAMED, FieldPart::NAME, PredOp::IN, {})));
	CHECK(Refused(P("status", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {"a", "b"})));
	CHECK(Refused(P("status", FieldKind::NAMED, FieldPart::NAME, PredOp::LT, {"Done"})));
	CHECK(Refused(P("status", FieldKind::NAMED, FieldPart::ID, PredOp::EQ, {"10001"})));
	CHECK(Refused(P("statusCategory", FieldKind::NAMED, FieldPart::NAME, PredOp::EQ, {"Done"}))); // unknown to us
}

TEST_CASE("texts are not sent: ~ is a fuzzy word search and = does not exist for them", "[filter]") {
	CHECK(Refused(P("summary", FieldKind::TEXT, FieldPart::VALUE, PredOp::EQ, {"Pump"})));
	CHECK(Refused(P("description", FieldKind::RICH_TEXT, FieldPart::VALUE, PredOp::EQ, {"Pump"})));
	CHECK(Refused(P("description", FieldKind::RICH_TEXT, FieldPart::VALUE, PredOp::IS_NOT_NULL)));
	CHECK(Refused(P("customfield_1", FieldKind::JSON, FieldPart::VALUE, PredOp::IS_NOT_NULL)));
}

TEST_CASE("projects, issues and users", "[filter]") {
	CHECK(Superset(P("project", FieldKind::PROJECT, FieldPart::KEY, PredOp::EQ, {"SUP"})) == R"(project = "SUP")");
	// a project's key wins over another project's name, so a name can find the wrong project
	CHECK(Refused(P("project", FieldKind::PROJECT, FieldPart::NAME, PredOp::EQ, {"Support"})));
	CHECK(Refused(P("project", FieldKind::PROJECT, FieldPart::KEY, PredOp::EQ, {"sup"})));
	CHECK(Superset(P("issuekey", FieldKind::ISSUE, FieldPart::KEY, PredOp::IN, {"SUP-1", "A_2B-30"})) ==
	      R"(issuekey IN ("SUP-1", "A_2B-30"))");
	CHECK(Superset(P("issuekey", FieldKind::ISSUE, FieldPart::ID, PredOp::EQ, {"10001"})) == "issuekey = 10001");
	CHECK(Superset(P("parent", FieldKind::ISSUE, FieldPart::KEY, PredOp::EQ, {"DEV-7"})) == R"(parent = "DEV-7")");
	CHECK(Refused(P("issuekey", FieldKind::ISSUE, FieldPart::KEY, PredOp::GT, {"SUP-1"}))); // SQL compares texts
	for (auto bad : {"SUP", "sup-1", "SUP-", "-1", "SUP-01", "SUP-1x", "SUP-1 ", "1"}) {
		INFO(bad);
		CHECK(Refused(P("issuekey", FieldKind::ISSUE, FieldPart::KEY, PredOp::EQ, {bad})));
	}
	for (auto bad : {"", "x", "01", "-1", "1 OR 1=1", "12345678901234567890"}) {
		INFO(bad);
		CHECK(Refused(P("issuekey", FieldKind::ISSUE, FieldPart::ID, PredOp::EQ, {bad})));
	}
	CHECK(Superset(P("assignee", FieldKind::USER, FieldPart::ID, PredOp::EQ, {"557058:0a1b-2c"})) ==
	      R"(assignee = "557058:0a1b-2c")");
	CHECK(Refused(P("assignee", FieldKind::USER, FieldPart::NAME, PredOp::EQ, {"Mara Lindqvist"})));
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
	CHECK(Refused(P("customfield_10010", FieldKind::NAMED_LIST, FieldPart::NAME, PredOp::HAS_ELEMENT, {"Sprint 1"})));
	CHECK(Refused(P("labels", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::EQ, {"leak"})));
	CHECK(Refused(P("labels", FieldKind::TEXT_LIST, FieldPart::VALUE, PredOp::IS_NOT_NULL)));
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
	CHECK(Refused(Created(PredOp::GE, "infinity")));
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
}

TEST_CASE("numbers are widened to whole numbers", "[filter]") {
	CHECK(Superset(Points(PredOp::EQ, {"5"})) == R"(cf[10016] = "5")");
	CHECK(Superset(Points(PredOp::EQ, {"5.0"})) == R"(cf[10016] = "5")");
	CHECK(Superset(Points(PredOp::EQ, {"-0.0"})) == R"(cf[10016] = "0")");
	CHECK(Superset(Points(PredOp::GT, {"2.5"})) == R"(cf[10016] >= "2")");
	CHECK(Superset(Points(PredOp::LE, {"-2.5"})) == R"(cf[10016] <= "-2")");
	CHECK(Superset(Points(PredOp::EQ, {"0.1"})) == R"((cf[10016] >= "0" AND cf[10016] <= "1"))");
	CHECK(Superset(Points(PredOp::IN, {"1", "2", "3"})) == R"(cf[10016] IN ("1", "2", "3"))");
	CHECK(Refused(Points(PredOp::IN, {"1", "2.5"})));
	for (auto bad : {"nan", "inf", "-inf", "1e300", "", "5x", " 5", "0x10"}) {
		INFO(bad);
		CHECK(Refused(Points(PredOp::EQ, {bad})));
	}
	// JQL reads timespent = 60 as minutes, the field holds seconds
	CHECK(Refused(P("timespent", FieldKind::NUMBER, FieldPart::VALUE, PredOp::EQ, {"60"})));
}

TEST_CASE("AND keeps what can be sent, OR needs all of it", "[filter]") {
	auto summary = P("summary", FieldKind::TEXT, FieldPart::VALUE, PredOp::EQ, {"x"});
	CHECK(Superset(Group(PredOp::AND, {Status("A"), summary, Status("B")})) == R"((status = "A" AND status = "B"))");
	CHECK(Superset(Group(PredOp::AND, {Status("A"), summary})) == R"(status = "A")");
	CHECK(Refused(Group(PredOp::AND, {summary})));
	CHECK(Refused(Group(PredOp::AND, {})));
	CHECK(Refused(Group(PredOp::OR, {})));
	CHECK(Refused(Group(PredOp::OR, {Status("A"), summary})));
	CHECK(Superset(Group(PredOp::OR, {Status("A"), Group(PredOp::AND, {Status("B"), summary})})) ==
	      R"((status = "A" OR status = "B"))");
	Pred other;
	CHECK(Refused(other));
}

TEST_CASE("nothing is exact until a real site has proved it", "[filter]") {
	const std::vector<Pred> sent {Status("Done"), Points(PredOp::EQ, {"5"}),
	                              P("issuekey", FieldKind::ISSUE, FieldPart::ID, PredOp::EQ, {"1"}),
	                              P("assignee", FieldKind::USER, FieldPart::ID, PredOp::IS_NOT_NULL)};
	for (auto &p : sent) {
		CHECK(Translate(p, SiteFacts()).pushed == Pushed::SUPERSET);
	}
}

TEST_CASE("no value can leave its quotes", "[filter][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	const std::vector<std::string> pieces {"\"", "\\", "'", ")", "(", " OR ", "a", "=", "\n", " ", "ü", "1", ","};
	const std::vector<FieldKind> kinds {FieldKind::NAMED,      FieldKind::OPTION,     FieldKind::USER,
	                                    FieldKind::ISSUE,      FieldKind::DATE,       FieldKind::TIMESTAMP,
	                                    FieldKind::NUMBER,     FieldKind::PROJECT,    FieldKind::TEXT,
	                                    FieldKind::NAMED_LIST, FieldKind::OPTION_LIST};
	for (int i = 0; i < FuzzRounds(20000); i++) {
		auto part = rng.Pick(std::vector<FieldPart> {FieldPart::VALUE, FieldPart::ID, FieldPart::KEY, FieldPart::NAME});
		auto op = rng.Pick(std::vector<PredOp> {PredOp::EQ, PredOp::IN, PredOp::GE, PredOp::HAS_ELEMENT});
		auto field = rng.Pick(std::vector<std::string> {"status", "customfield_1", "issuekey", "fixVersions"});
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
