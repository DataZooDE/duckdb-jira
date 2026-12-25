// Pauses with a clock that only moves when told: nothing here sleeps.
#include <catch2/catch_test_macros.hpp>
#include "jira_retry.hpp"

#include "../../datazoo-http/test/http_script.hpp"

using namespace duckdb::jira;
using namespace datazoo::http;
using script::Answer;

namespace {

struct Site {
	script::FakeClock clock;
	script::FakeSite wire {clock};
	ConnectionPool pool;
	std::shared_ptr<SiteTraffic> traffic = std::make_shared<SiteTraffic>();

	explicit Site(std::deque<Attempt> answers) {
		wire.answers = std::move(answers);
	}
	Outcome Ask(RetryLimits limits, Repeat repeat = Repeat::SAFE) {
		auto request = Request::Make("POST", ParseUrl("https://acme.atlassian.net/rest/api/3/search/jql"));
		request.repeat = repeat;
		return Exchange({wire, pool, traffic->governor, clock}, request, Canceller(),
		                RetryPolicy(limits, traffic, clock))
		    .Run();
	}
	int64_t Left() const {
		return traffic->PauseLeft(clock.now);
	}
};

Attempt Later(int status, const std::string &retry_after) {
	return Answer(status, {{"retry-after", retry_after}});
}

} // namespace

TEST_CASE("Retry-After: 90 is waited for if 120 seconds are allowed", "[retry]") {
	for (int status : {429, 503}) {
		Site site({Later(status, "90"), Answer(200)});
		const auto out = site.Ask({5, 120});
		CHECK(out.attempt.response.status == 200);
		CHECK(out.attempts == 2);
		CHECK(site.clock.Slept() == 90000);
	}
}

TEST_CASE("and fails at once if 60 are", "[retry]") {
	for (int status : {429, 503}) {
		Site site({Later(status, "90"), Answer(200)});
		const auto out = site.Ask({5, 60});
		CHECK(out.attempt.response.status == status);
		CHECK(out.attempts == 1);
		CHECK(site.clock.Slept() == 0);
		// the next statement knows it too
		CHECK(site.Left() == 90);
		site.clock.now += std::chrono::milliseconds(29500);
		CHECK(site.Left() == 61);
		site.clock.now += std::chrono::seconds(60);
		CHECK(site.Left() == 1);
		site.clock.now += std::chrono::seconds(1);
		CHECK(site.Left() == 0);
	}
}

TEST_CASE("the limit itself is allowed", "[retry]") {
	Site site({Later(429, "60"), Answer(200)});
	CHECK(site.Ask({5, 60}).attempt.response.status == 200);
	CHECK(site.clock.Slept() == 60000);
	Site none({Later(429, "0"), Answer(200)});
	CHECK(none.Ask({5, 0}).attempt.response.status == 200);
	Site one({Later(429, "1"), Answer(200)});
	CHECK(one.Ask({5, 0}).attempt.response.status == 429);
}

TEST_CASE("a pause is remembered as long as the longest one", "[retry]") {
	Site site({Later(429, "90"), Later(429, "5"), Answer(200)});
	CHECK(site.Ask({0, 60}).attempt.response.status == 429);
	CHECK(site.Ask({0, 60}).attempt.response.status == 429); // the governor let it go after 60 seconds
	CHECK(site.Left() == 30);
}

TEST_CASE("Retry-After as a date", "[retry]") {
	const Response date {429, {{"retry-after", "Tue, 14 Nov 2023 22:14:50 GMT"}}, ""};
	CHECK(AskedPause(date, 1700000000) == 90); // 22:13:20
	CHECK(AskedPause(date, 1700001000) == 0);
	CHECK(AskedPause({429, {{"retry-after", "soon"}}, ""}, 0) == -1);
	CHECK(AskedPause({429, {}, ""}, 0) == -1);
	Site far({Later(429, "Fri, 31 Dec 9999 23:59:59 GMT")});
	CHECK(far.Ask({5, 60}).attempts == 1);
	CHECK(far.Left() > 900000000);
	Site site({Later(429, "Tue, 14 Nov 2023 22:14:50 GMT"), Answer(200)});
	CHECK(site.Ask({5, 60}).attempts == 1);
}

TEST_CASE("how often a request is repeated", "[retry]") {
	Site site({Answer(503)});
	CHECK(site.Ask({3, 120}).attempts == 4);
	CHECK(site.Left() == 0); // the site did not say for how long
	Site once({Answer(429)});
	CHECK(once.Ask({0, 120}).attempts == 1);
	Site gateway({Answer(504), Answer(200)});
	CHECK(gateway.Ask({5, 120}).attempts == 2);
	Site write({Answer(503), Answer(201)}); // it may have been carried out
	CHECK(write.Ask({5, 120}, Repeat::NOT_PROCESSED_ONLY).attempt.response.status == 503);
	Site broken({script::Fail(Failure::RECEIVE, Sent::YES), Answer(200)});
	CHECK(broken.Ask({5, 120}).attempts == 2);
}

TEST_CASE("an answer that is no refusal is not a pause", "[retry]") {
	Site site({Later(200, "90")});
	CHECK(site.Ask({5, 60}).attempt.response.status == 200);
	CHECK(site.Left() == 0);
}

TEST_CASE("the largest limit that the setting takes", "[retry]") {
	Site site({Later(429, "90"), Answer(200)});
	CHECK(site.Ask({5, INT64_MAX}).attempt.response.status == 200);
	CHECK(site.clock.Slept() == 90000);
}

static Attempt ForOneIssue(const std::string &retry_after) {
	return Answer(429, {{"retry-after", retry_after}, {"ratelimit-reason", "jira-per-issue-on-write"}});
}

TEST_CASE("a 429 for one issue does not pause the site", "[retry]") {
	Site once({ForOneIssue("5")});
	CHECK(once.Ask({0, 120}, Repeat::NOT_PROCESSED_ONLY).attempt.response.status == 429);
	CHECK(once.Left() == 0);
	CHECK(once.traffic->governor.governor.Window() == 0); // and the governor's window is not halved
	// the request itself is waited for and repeated, as the answer says that nothing happened
	Site site({ForOneIssue("5"), Answer(200)});
	const auto out = site.Ask({5, 120}, Repeat::NOT_PROCESSED_ONLY);
	CHECK(out.attempt.response.status == 200);
	CHECK(out.attempts == 2);
	CHECK(site.clock.Slept() == 5000);
}

TEST_CASE("a long pause for one issue ends the request and nothing else", "[retry]") {
	Site site({ForOneIssue("90")});
	const auto out = site.Ask({5, 60}, Repeat::NOT_PROCESSED_ONLY);
	CHECK(out.attempt.response.status == 429);
	CHECK(out.attempts == 1);
	CHECK(site.Left() == 0);
	// the next request goes out at once
	site.wire.answers = {Answer(200)};
	CHECK(site.Ask({5, 60}).attempt.response.status == 200);
	CHECK(site.clock.Slept() == 0);
}

TEST_CASE("other reasons of a 429 pause the site", "[retry]") {
	Site site({Answer(429, {{"retry-after", "90"}, {"ratelimit-reason", "jira-burst-based"}})});
	CHECK(site.Ask({5, 60}).attempts == 1);
	CHECK(site.Left() == 90);
	CHECK(site.traffic->governor.governor.Window() != 0);
}
