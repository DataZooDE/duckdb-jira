// How long a request may wait when Jira asks for a pause (duckdb-layer.md §10). Over datazoo-http's exchange, which
// knows neither DuckDB nor sockets.
#pragma once

#include <memory>
#include <mutex>

#include "datazoo/http/exchange.hpp"

namespace duckdb {
namespace jira {

struct RetryLimits {
	int max_retries = 5;            //!< jira_max_retries
	int64_t max_wait_seconds = 120; //!< jira_max_retry_wait
};

//! What the requests of this process to one site have in common, whatever their login.
class SiteTraffic {
public:
	datazoo::http::SharedGovernor governor;

	//! The governor pauses for jira_max_retry_wait at most. What is left of a longer pause is known here, so that the
	//! next statement fails at once too, instead of waiting for nothing. Rounded up; 0: none.
	int64_t PauseLeft(datazoo::http::TimePoint now) const;
	void Paused(datazoo::http::TimePoint until);

private:
	mutable std::mutex lock;
	datazoo::http::TimePoint until = datazoo::http::TimePoint::min();
};

//! The seconds in Retry-After, or until its date; -1 without one.
int64_t AskedPause(const datazoo::http::Response &answer, int64_t unix_seconds);

//! Waits for Retry-After up to the limit; an answer that asks for more is the last one. Whoever replaces `give_up` or
//! `observe` has to call these.
datazoo::http::Policy RetryPolicy(const RetryLimits &limits, std::shared_ptr<SiteTraffic> traffic,
                                  datazoo::http::Clock &clock);

} // namespace jira
} // namespace duckdb
