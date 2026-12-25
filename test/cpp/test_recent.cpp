#include <catch2/catch_test_macros.hpp>
#include "jira_recent.hpp"

#include <algorithm>
#include <atomic>
#include <thread>

using namespace duckdb::jira;
using std::chrono::milliseconds;
using std::chrono::minutes;
using Names = std::vector<std::string>;

static const RecentIssues::TimePoint START {std::chrono::hours(1000)};

TEST_CASE("issues changed in the last 10 minutes, the newest first", "[recent]") {
	RecentIssues recent;
	CHECK(recent.Of(START).empty());
	recent.Remember({"10001"}, START);
	recent.Remember({"10002", "DEV-7"}, START + minutes(1));
	recent.Remember({}, START + minutes(2));
	recent.Remember({"10003"}, START + minutes(3));
	auto now = recent.Of(START + minutes(3));
	REQUIRE(now.size() == 4);
	CHECK(now.front() == "10003");
	CHECK(now.back() == "10001");
	CHECK(recent.Of(START + minutes(10)).size() == 4);
	CHECK(recent.Of(START + minutes(10) + milliseconds(1)).size() == 3);
	CHECK(recent.Of(START + minutes(12)) == Names {"10003"});
	CHECK(recent.Of(START + minutes(14)).empty());
	// what is forgotten does not come back, whatever time a later question names
	CHECK(recent.Of(START).empty());
}

TEST_CASE("an issue that is changed again counts from then", "[recent]") {
	RecentIssues recent;
	recent.Remember({"10001"}, START);
	recent.Remember({"10002"}, START + minutes(1));
	recent.Remember({"10001"}, START + minutes(5));
	CHECK(recent.Of(START + minutes(5)) == Names {"10001", "10002"});
	CHECK(recent.Of(START + minutes(15)) == Names {"10001"});
	// two threads can come in the other order than their clocks
	recent.Remember({"10001"}, START + minutes(4));
	CHECK(recent.Of(START + minutes(15)) == Names {"10001"});
}

TEST_CASE("issues remembered by many threads", "[recent]") {
	RecentIssues recent;
	std::atomic<int> wrong {0};
	std::vector<std::thread> threads;
	for (int t = 0; t < 8; t++) {
		threads.emplace_back([&, t] {
			for (int i = 0; i < 100; i++) {
				const auto id = std::to_string(1000 * (t + 1) + i);
				recent.Remember({id, "10001"}, START);
				const auto now = recent.Of(START);
				wrong +=
				    std::count(now.begin(), now.end(), id) != 1 || std::count(now.begin(), now.end(), "10001") != 1;
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(wrong == 0);
	CHECK(recent.Of(START).size() == 801);
}
