// The issues that a login changed lately. Jira's search can still miss them, so a scan asks for them by id. No DuckDB.
#pragma once

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
namespace jira {

//! One per login. Any thread.
class RecentIssues {
public:
	using TimePoint = std::chrono::steady_clock::time_point;

	//! Ids or keys: jira_request knows only what stands in the path.
	void Remember(const std::vector<std::string> &ids_or_keys, TimePoint now);
	//! Those of the last 10 minutes, the newest first. Forgets the others.
	std::vector<std::string> Of(TimePoint now);

private:
	std::mutex lock;
	std::map<std::string, TimePoint> changed;
};

} // namespace jira
} // namespace duckdb
