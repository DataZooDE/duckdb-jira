#include "jira_recent.hpp"

#include <algorithm>

namespace duckdb {
namespace jira {

namespace {

constexpr std::chrono::minutes KEPT {10};

void Forget(std::map<std::string, RecentIssues::TimePoint> &changed, RecentIssues::TimePoint now) {
	for (auto it = changed.begin(); it != changed.end();) {
		it = now - it->second > KEPT ? changed.erase(it) : std::next(it);
	}
}

} // namespace

void RecentIssues::Remember(const std::vector<std::string> &ids_or_keys, TimePoint now) {
	std::lock_guard<std::mutex> guard(lock);
	Forget(changed, now); // also if nobody ever asks
	for (auto &issue : ids_or_keys) {
		auto &at = changed.emplace(issue, now).first->second;
		at = std::max(at, now);
	}
}

std::vector<std::string> RecentIssues::Of(TimePoint now) {
	std::vector<std::pair<TimePoint, std::string>> found;
	{
		std::lock_guard<std::mutex> guard(lock);
		Forget(changed, now);
		for (auto &issue : changed) {
			found.emplace_back(issue.second, issue.first);
		}
	}
	std::sort(found.rbegin(), found.rend());
	std::vector<std::string> out;
	for (auto &issue : found) {
		out.push_back(std::move(issue.second));
	}
	return out;
}

} // namespace jira
} // namespace duckdb
