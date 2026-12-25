#include "jira_retry.hpp"

#include <algorithm>

namespace duckdb {
namespace jira {

using namespace datazoo::http; // NOLINT
using std::chrono::seconds;

//! Thirty years: as nanoseconds it does not overflow, which a Retry-After in the year 9999 would.
static constexpr int64_t LONGEST = 1000000000;

//! Jira's limit on writes to one issue (writes.md, L-1): the request waits, everybody else goes on.
static Judgement Judge(const Attempt &answered) {
	auto judged = JudgeByStatus(answered);
	if (answered.response.status == 429 &&
	    answered.response.Header("ratelimit-reason") == "jira-per-issue-on-write") {
		judged.throttled = false;
	}
	return judged;
}

int64_t SiteTraffic::PauseLeft(TimePoint now) const {
	std::lock_guard<std::mutex> guard(lock);
	if (until <= now) {
		return 0;
	}
	return std::chrono::duration_cast<seconds>(until - now + seconds(1) - std::chrono::nanoseconds(1)).count();
}

void SiteTraffic::Paused(TimePoint until_p) {
	std::lock_guard<std::mutex> guard(lock);
	until = std::max(until, until_p);
}

int64_t AskedPause(const Response &answer, int64_t unix_seconds) {
	const auto pause = ParseRetryAfter(answer.Header("retry-after"), unix_seconds);
	return pause.count() < 0 ? -1 : std::min<int64_t>(std::chrono::duration_cast<seconds>(pause).count(), LONGEST);
}

Policy RetryPolicy(const RetryLimits &limits, std::shared_ptr<SiteTraffic> traffic, Clock &clock) {
	const auto most = std::min(limits.max_wait_seconds, LONGEST);
	Policy policy;
	policy.max_retries = limits.max_retries;
	policy.longest_retry_after = seconds(most);
	policy.give_up = [most, &clock](const Attempt &attempt, int) {
		return attempt.Answered() && AskedPause(attempt.response, clock.UnixSeconds()) > most;
	};
	policy.judge = Judge;
	policy.observe = [traffic, &clock](const Request &, const Attempt &attempt) {
		const auto pause = AskedPause(attempt.response, clock.UnixSeconds());
		if (Judge(attempt).throttled && pause > 0) { // the rule for when the whole site pauses
			traffic->Paused(clock.Now() + seconds(pause));
		}
	};
	return policy;
}

} // namespace jira
} // namespace duckdb
