#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <map>

#include "jira_answers.hpp"
#include "jira_blocks.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

using Texts = std::vector<std::string>;

static Texts Ids(int first, int count) {
	Texts ids;
	for (int i = 0; i < count; i++) {
		ids.push_back(std::to_string(first + i));
	}
	return ids;
}

static std::vector<FieldColumn> Columns(int count, FieldKind kind = FieldKind::TEXT) {
	std::vector<FieldColumn> columns;
	for (int i = 0; i < count; i++) {
		const auto id = "customfield_" + std::to_string(10000 + i);
		columns.push_back({id, id, id, kind});
	}
	return columns;
}

static bool Is(const BlockRule &rule, size_t first, size_t most) {
	return rule.first == first && rule.most == most;
}

TEST_CASE("the fields decide how many issues fit into a request", "[blocks]") {
	CHECK(Is(RuleFor({}), 1000, 1000));
	CHECK(Is(RuleFor(Columns(1)), 1000, 1000));
	CHECK(Is(RuleFor(Columns(99)), 1000, 1000)); // and project
	CHECK(Is(RuleFor(Columns(100)), 100, 100));
	auto with_project = Columns(99);
	with_project.push_back({"project", "project", "Project", FieldKind::PROJECT});
	CHECK(Is(RuleFor(with_project), 1000, 1000));
	with_project.push_back(with_project[0]); // one field, asked for once
	CHECK(Is(RuleFor(with_project), 1000, 1000));
	CHECK(Is(RuleFor(Columns(1, FieldKind::RICH_TEXT)), 200, 1000));
	CHECK(Is(RuleFor(Columns(1, FieldKind::JSON)), 200, 1000));
	CHECK(Is(RuleFor(Columns(100, FieldKind::JSON)), 100, 100));
	for (auto id : {"attachment", "comment", "issuelinks", "votes", "watches", "worklog"}) {
		CHECK(Is(RuleFor({{id, id, id, FieldKind::JSON}}), 100, 100));
	}
}

TEST_CASE("blocks aim at 8 MB by what was seen", "[blocks]") {
	const BlockRule rich {200, 1000};
	const size_t mb = 1024 * 1024;
	CHECK(NextBlock(rich, 0, 0) == 200);
	CHECK(NextBlock(rich, 0, 100) == 200); // a block of which nothing was left says nothing about the size
	CHECK(NextBlock(rich, 200, 0) == 200);
	CHECK(NextBlock(rich, 200, 4 * mb) == 399); // rounded down
	CHECK(NextBlock(rich, 200, 200 * 1024) == 1000);
	CHECK(NextBlock(rich, 200, 80 * mb) == 19);
	CHECK(NextBlock(rich, 1, 20 * mb) == 1);
	CHECK(NextBlock({1000, 1000}, 1000, 16 * mb) == 499);
	CHECK(NextBlock({100, 100}, 100, 1) == 100);
	const auto most = std::numeric_limits<size_t>::max();
	CHECK(NextBlock(rich, most, most) == 1000);
	CHECK(NextBlock(rich, 1, most) == 1);
	CHECK(NextBlock(rich, most, 1) == 1000);
}

TEST_CASE("a plan hands out its ids in order", "[blocks]") {
	BlockPlan plan(Ids(1, 5), 2);
	CHECK(plan.Next() == Ids(1, 2));
	CHECK(plan.Next() == Ids(3, 2));
	CHECK(plan.Next() == Ids(5, 1));
	CHECK(plan.Next().empty());
	CHECK(plan.Next().empty());
	CHECK(BlockPlan({}, 100).Next().empty());
	BlockPlan zero(Ids(1, 2), 0);
	CHECK(zero.Next() == Ids(1, 1));
	BlockPlan twice({"1", "2", "1", "3", "2"}, 2);
	CHECK(twice.Next() == Ids(1, 2));
	CHECK(twice.Next() == Ids(3, 1));
	CHECK(twice.Next().empty());
}

TEST_CASE("a heavy block is halved, down to one issue", "[blocks]") {
	BlockPlan plan(Ids(1, 7), 5);
	CHECK(plan.Next() == Ids(1, 5));
	CHECK(plan.Halve());
	CHECK(plan.Next() == Ids(1, 3));
	CHECK(plan.Halve());
	CHECK(plan.Next() == Ids(1, 2));
	CHECK(plan.Halve());
	CHECK(plan.Next() == Ids(1, 1));
	CHECK_FALSE(plan.Halve());
	CHECK(plan.Next() == Ids(2, 1));
	CHECK(plan.Next() == Ids(3, 1));
	CHECK(plan.Next() == Ids(4, 2));
	CHECK(plan.Next() == Ids(6, 2));
	CHECK(plan.Next().empty());
}

TEST_CASE("undelivered issues are asked for in tenths, then alone", "[blocks]") {
	BlockPlan plan(Ids(1, 40), 25);
	CHECK(plan.Next() == Ids(1, 25));
	CHECK(plan.Again(Ids(4, 5))); // a tenth of 25 is 3
	CHECK(plan.Next() == Ids(26, 15));
	CHECK(plan.Again({}));
	CHECK(plan.Next() == Ids(4, 3));
	CHECK(plan.Again({"6", "4"}));
	CHECK(plan.Next() == Ids(7, 2));
	CHECK(plan.Next() == Texts {"6"});
	CHECK_FALSE(plan.Again({"6"}));
	CHECK(plan.Next() == Texts {"4"});
	CHECK(plan.Next().empty());
}

TEST_CASE("a single issue gets as many tries as one in a large block", "[blocks]") {
	BlockPlan plan({"1"}, 100);
	for (int i = 0; i < 2; i++) {
		CHECK(plan.Next() == Texts {"1"});
		CHECK(plan.Again({"1"}));
	}
	CHECK(plan.Next() == Texts {"1"});
	CHECK_FALSE(plan.Again({"1"}));
	CHECK(plan.Next().empty());
}

TEST_CASE("a tenth that is too heavy is halved and still followed by single tries", "[blocks]") {
	BlockPlan plan(Ids(1, 40), 40);
	CHECK(plan.Next() == Ids(1, 40));
	CHECK(plan.Again(Ids(1, 4)));
	CHECK(plan.Next() == Ids(1, 4));
	CHECK(plan.Halve());
	CHECK(plan.Next() == Ids(1, 2));
	CHECK(plan.Again({"2"}));
	CHECK(plan.Next() == Ids(3, 2));
	CHECK(plan.Next() == Texts {"2"});
	CHECK_FALSE(plan.Again({"2"}));
	CHECK(plan.Next().empty());
}

TEST_CASE("nothing can be asked again when no block is open", "[blocks]") {
	BlockPlan plan(Ids(1, 4), 4);
	CHECK_FALSE(plan.Halve());
	CHECK_FALSE(plan.Again({"1"}));
	CHECK(plan.Next() == Ids(1, 4));
	CHECK(plan.Again({"1"}));
	CHECK_FALSE(plan.Again({"1"})); // said twice, it would come twice
	CHECK_FALSE(plan.Halve());
	CHECK(plan.Next() == Ids(1, 1));
	CHECK(plan.Next().empty());
	CHECK_FALSE(plan.Again({"1"}));
}

namespace {

enum class End { NONE, BROUGHT, GONE, OUTSIDE, ERROR };

struct FakeIssue {
	End end = End::BROUGHT;
	int failures = 0; //!< so many answers name it in issueErrors before one brings it
	int weight = 1;
};

const int MOST_WEIGHT = 50;

//! A Jira that answers as it likes: in any order, too heavy, too slow, or not everything at once.
struct FakeJira {
	Rng &rng;
	std::map<std::string, FakeIssue> issues;

	bool TooHeavy(const Texts &asked) {
		int weight = 0;
		for (auto &id : asked) {
			weight += issues[id].weight;
		}
		return weight > MOST_WEIGHT || (asked.size() > 1 && rng.Int(0, 9) == 0);
	}

	std::string Answer(const Texts &asked) {
		Texts found, failed;
		for (auto &id : asked) {
			auto &issue = issues[id];
			if (issue.failures > 0) {
				issue.failures--;
				failed.push_back(R"({"id":")" + id + R"(","errorMessage":"later"})");
			} else if (issue.end == End::BROUGHT || issue.end == End::OUTSIDE) {
				found.push_back(R"({"id":")" + id + R"(","key":"X-1","fields":{"project":{"id":")" +
				                (issue.end == End::BROUGHT ? "1" : "2") + R"("}}})");
			}
		}
		std::shuffle(found.begin(), found.end(), rng.gen);
		std::shuffle(failed.begin(), failed.end(), rng.gen);
		return R"({"issues":[)" + Join(found) + R"(],"issueErrors":[)" + Join(failed) + "]}";
	}

	static std::string Join(const Texts &parts) {
		std::string out;
		for (auto &p : parts) {
			out += (out.empty() ? "" : ",") + p;
		}
		return out;
	}
};

} // namespace

TEST_CASE("every id is brought, gone, outside or an error, once", "[blocks][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int round = 0; round < FuzzRounds(300); round++) {
		const int count = rng.Int(1, 120);
		FakeJira jira {rng, {}};
		std::map<std::string, End> expected, seen;
		auto ids = Ids(1000, count);
		std::shuffle(ids.begin(), ids.end(), rng.gen);
		for (auto &id : ids) {
			FakeIssue issue;
			issue.end = rng.Pick(std::vector<End> {End::BROUGHT, End::BROUGHT, End::GONE, End::OUTSIDE});
			issue.failures = issue.end != End::GONE && rng.Int(0, 4) == 0 ? rng.Int(1, 4) : 0;
			issue.weight = rng.Int(0, 40) == 0 ? MOST_WEIGHT + 1 : rng.Int(0, 5);
			expected[id] = issue.failures > 2 || issue.weight > MOST_WEIGHT ? End::ERROR : issue.end;
			jira.issues[id] = issue;
		}
		BlockPlan plan(ids, static_cast<size_t>(rng.Int(1, 130)));
		const auto ends = [&](const std::string &id, End end) {
			REQUIRE(seen[id] == End::NONE);
			seen[id] = end;
		};
		int requests = 0;
		size_t gone = 0, outside = 0;
		for (auto asked = plan.Next(); !asked.empty(); asked = plan.Next()) {
			REQUIRE(++requests <= 6 * count);
			if (jira.TooHeavy(asked)) {
				if (!plan.Halve()) {
					REQUIRE(asked.size() == 1);
					ends(asked[0], End::ERROR);
				}
				continue;
			}
			FetchedPage page;
			std::string error;
			REQUIRE(
			    ReadFetchedPage(jira.Answer(asked), asked, Asked::IDS, ProjectScope {{"1"}, {}}, page, error));
			REQUIRE(page.issues.size() + page.again.size() + page.gone + page.outside == asked.size());
			for (auto issue : page.issues) {
				ends(JsonText(issue, "id"), End::BROUGHT);
			}
			gone += page.gone;
			outside += page.outside;
			if (!plan.Again(page.again)) {
				for (auto &id : page.again) {
					ends(id, End::ERROR);
				}
			}
		}
		// gone and outside are only counted, so their ids are the ones that are left.
		size_t expected_gone = 0, expected_outside = 0;
		for (auto &e : expected) {
			INFO(e.first);
			expected_gone += e.second == End::GONE;
			expected_outside += e.second == End::OUTSIDE;
			REQUIRE(seen[e.first] == (e.second == End::GONE || e.second == End::OUTSIDE ? End::NONE : e.second));
		}
		REQUIRE((gone == expected_gone && outside == expected_outside));
	}
}
