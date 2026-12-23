#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <set>
#include <stdexcept>

#include "jira_ids.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

TEST_CASE("an id is a number as Jira writes it", "[ids]") {
	uint64_t id = 7;
	CHECK((ParseIssueId("1", id) && id == 1));
	CHECK((ParseIssueId("10042", id) && id == 10042));
	CHECK((ParseIssueId("999999999999999999", id) && id == 999999999999999999ULL)); // 18 digits
	id = 7;
	for (auto text : {"", "0", "010042", "1000000000000000000", "18446744073709551617", "-1", "+1", " 1", "1 ", "1.0",
	                  "1e3", "0x1", "DEV-1", "1,2", "\xD9\xA1"}) {
		INFO(text);
		CHECK_FALSE(ParseIssueId(text, id));
	}
	CHECK_FALSE(ParseIssueId(std::string("1\0", 2), id));
	CHECK(id == 7);
}

TEST_CASE("a key is a project and a number", "[ids]") {
	for (auto text : {"SUP-1", "sup-1", "A1_B-20", "X-1", "DEV-999999999999999999"}) {
		INFO(text);
		CHECK(IsIssueKey(text));
	}
	for (auto text : {"", "SUP", "SUP-", "-1", "1-1", "_A-1", "SUP-0", "SUP-01", "SUP-1 ", " SUP-1", "SUP-1-2", "SUP 1",
	                  "SUP-1a", "SUP\"-1", "S\xC3\x9CP-1", "SUP/-1", "10042", "SUP-1000000000000000000"}) {
		INFO(text);
		CHECK_FALSE(IsIssueKey(text));
	}
	CHECK_FALSE(IsIssueKey(std::string("SUP-1\0", 6)));
}

TEST_CASE("a set takes each id once", "[ids]") {
	const auto most = std::numeric_limits<uint64_t>::max();
	IdSet set;
	for (uint64_t id : {uint64_t(0), uint64_t(65535), uint64_t(65536), uint64_t(999999999999999999), most}) {
		CHECK(set.Insert(id));
		CHECK_FALSE(set.Insert(id));
	}
	CHECK(set.Size() == 5);
}

TEST_CASE("a chunk of the set stays right when it turns into bits", "[ids]") {
	IdSet set; // downwards and in steps, so that the sorted list is written at its front
	for (uint64_t i = 20000; i > 0; i--) {
		REQUIRE(set.Insert(i * 3));
		REQUIRE_FALSE(set.Insert(i * 3));
	}
	CHECK(set.Size() == 20000);
	for (uint64_t id = 1; id <= 60000; id++) {
		REQUIRE(set.Insert(id) == (id % 3 != 0));
	}
	CHECK(set.Size() == 60000);
}

TEST_CASE("a million ids need little memory", "[ids]") {
	const size_t million = 1000000;
	CHECK(IdSet().Bytes() == 0);
	IdSet neighbours;
	for (size_t i = 0; i < million; i++) {
		neighbours.Insert(10000 + i);
	}
	CHECK(neighbours.Size() == million);
	CHECK(neighbours.Bytes() >= million / 8);
	CHECK(neighbours.Bytes() < 200 * 1024);

	Rng rng; // every hundredth id of a big site
	IdSet scattered;
	for (size_t i = 0; i < million; i++) { // a few of them twice
		scattered.Insert(static_cast<uint64_t>(rng.Int(1, 100000000)));
	}
	CHECK(scattered.Bytes() >= 2 * scattered.Size());
	CHECK(scattered.Bytes() < 5 * million);

	IdSet worst; // hardly two ids share a chunk; no Jira has such ids, so fewer will do
	std::uniform_int_distribution<uint64_t> any(1, 999999999999999999ULL);
	for (size_t i = 0; i < million / 10; i++) {
		worst.Insert(any(rng.gen));
	}
	CHECK(worst.Bytes() < 80 * worst.Size());
}

TEST_CASE("the set does what std::set does", "[ids][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int round = 0; round < FuzzRounds(20); round++) {
		IdSet set;
		std::set<uint64_t> expected;
		const uint64_t base = std::uniform_int_distribution<uint64_t>(0, 999999999999000000ULL)(rng.gen);
		const int spread = rng.Pick(std::vector<int> {10, 5000, 70000, 1000000});
		for (int i = rng.Int(1, 20000); i > 0; i--) {
			const auto id = base + static_cast<uint64_t>(rng.Int(0, spread));
			REQUIRE(set.Insert(id) == expected.insert(id).second);
			REQUIRE(set.Size() == expected.size());
		}
		for (auto id : expected) {
			REQUIRE_FALSE(set.Insert(id));
		}
	}
}

TEST_CASE("a scope names its projects by id", "[ids]") {
	ProjectScope all;
	CHECK(all.Allows("10000"));
	CHECK(all.Allows(""));
	CHECK(all.Condition().empty());
	ProjectScope two {{"10000", "10001"}, {"DEV", "SUP"}};
	CHECK(two.Allows("10000"));
	CHECK(two.Allows("10001"));
	for (auto id : {"", "1000", "100000", "10002", "DEV"}) {
		CHECK_FALSE(two.Allows(id));
	}
	CHECK(two.Condition() == "project IN (10000, 10001)");
	CHECK(ProjectScope {{"10000"}, {}}.Condition() == "project IN (10000)");
}

TEST_CASE("a scope that would lose its limit is an error", "[ids]") {
	const ProjectScope only_keys {{}, {"DEV"}};
	CHECK_THROWS_AS(only_keys.Allows("10000"), std::logic_error);
	CHECK_THROWS_AS(only_keys.Condition(), std::logic_error);
	const ProjectScope no_id {{"10000", "1) OR (id > 0"}, {}};
	CHECK_THROWS_AS(no_id.Allows("10001"), std::logic_error);
	CHECK_THROWS_AS(no_id.Condition(), std::logic_error);
}
