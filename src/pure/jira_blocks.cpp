#include "jira_blocks.hpp"

#include <algorithm>
#include <set>
#include <unordered_set>

namespace duckdb {
namespace jira {

namespace {

const size_t TARGET_BYTES = size_t(8) << 20;
const size_t MAX_SIMPLE_FIELDS = 100;
//! Jira gives these for 100 issues at a time (J-66: tried for every field of a site).
const std::set<std::string> LIMITED {"attachment", "comment", "issuelinks", "votes", "watches", "worklog"};

} // namespace

BlockRule RuleFor(const std::vector<FieldColumn> &columns) {
	std::set<std::string> fields {"project"};
	bool heavy = false;
	for (auto &c : columns) {
		if (LIMITED.count(c.field_id)) {
			return {100, 100};
		}
		fields.insert(c.field_id);
		heavy = heavy || c.kind == FieldKind::RICH_TEXT || c.kind == FieldKind::JSON;
	}
	if (fields.size() > MAX_SIMPLE_FIELDS) {
		return {100, 100};
	}
	return {heavy ? size_t(200) : size_t(1000), 1000};
}

size_t NextBlock(const BlockRule &rule, size_t issues_seen, size_t bytes_seen) {
	if (issues_seen == 0 || bytes_seen == 0) {
		return rule.first;
	}
	const size_t per_issue = bytes_seen / issues_seen + (bytes_seen % issues_seen != 0);
	return std::max<size_t>(1, std::min(rule.most, TARGET_BYTES / per_issue));
}

BlockPlan::BlockPlan(std::vector<std::string> ids, size_t size) {
	std::unordered_set<std::string> seen;
	ids.erase(std::remove_if(ids.begin(), ids.end(), [&](const std::string &id) { return !seen.insert(id).second; }),
	          ids.end());
	Add(ids, std::max<size_t>(1, size), Round::FIRST);
}

void BlockPlan::Add(const std::vector<std::string> &ids, size_t size, Round round) {
	for (size_t first = 0; first < ids.size();) {
		const auto count = std::min(size, ids.size() - first);
		const auto begin = ids.begin() + static_cast<std::ptrdiff_t>(first);
		waiting.push_back({{begin, begin + static_cast<std::ptrdiff_t>(count)}, round});
		first += count;
	}
}

std::vector<std::string> BlockPlan::Next() {
	open = Piece();
	if (!waiting.empty()) {
		open = std::move(waiting.front());
		waiting.pop_front();
	}
	return open.ids;
}

bool BlockPlan::Halve() {
	if (open.ids.size() < 2) {
		return false;
	}
	const auto middle = open.ids.begin() + static_cast<std::ptrdiff_t>((open.ids.size() + 1) / 2);
	Piece first {{open.ids.begin(), middle}, open.round}, second {{middle, open.ids.end()}, open.round};
	waiting.push_front(std::move(second));
	waiting.push_front(std::move(first));
	open = Piece();
	return true;
}

bool BlockPlan::Again(const std::vector<std::string> &ids) {
	if (ids.empty()) {
		return true;
	}
	if (open.ids.empty() || open.round == Round::ALONE) {
		return false;
	}
	if (open.round == Round::FIRST) {
		Add(ids, (open.ids.size() + 9) / 10, Round::TENTHS);
	} else {
		Add(ids, 1, Round::ALONE);
	}
	open = Piece();
	return true;
}

} // namespace jira
} // namespace duckdb
