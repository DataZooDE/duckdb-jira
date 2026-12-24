#include "jira_links.hpp"

#include <set>
#include <utility>

#include "jira_ids.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

bool IsAbsent(yyjson_val *value) {
	return !value || yyjson_is_null(value);
}

bool IsId(const std::string &text) {
	uint64_t number;
	return ParseIssueId(text, number);
}

} // namespace

bool ReadIssueLinks(yyjson_val *field, const std::string &issue_id, std::vector<IssueLink> &out, std::string &error) {
	if (IsAbsent(field)) {
		return true;
	}
	const auto fail_list = [&](const std::string &what) {
		error = "Jira's links of issue " + issue_id + " " + what;
		return false;
	};
	if (!yyjson_is_arr(field)) {
		return fail_list("came without a list, so some could be missing");
	}
	std::vector<IssueLink> links;
	std::set<std::pair<std::string, LinkDirection>> known;
	size_t i, n;
	yyjson_val *entry;
	yyjson_arr_foreach(field, i, n, entry) {
		IssueLink link;
		link.id = JsonText(entry, "id");
		if (!IsId(link.id)) { // their ids look like those of issues
			return fail_list("came with one that has no usable id");
		}
		const auto fail = [&](const std::string &what) {
			error = "Jira's link " + link.id + " of issue " + issue_id + " " + what;
			return false;
		};
		const auto inward = JsonMember(entry, "inwardIssue"), outward = JsonMember(entry, "outwardIssue");
		if (!IsAbsent(inward) && !IsAbsent(outward)) {
			return fail("names both an inward and an outward issue, so its direction is not known");
		}
		link.type = JsonMember(entry, "type");
		const auto other = IsAbsent(outward) ? inward : outward;
		if (!IsAbsent(other)) {
			link.direction = IsAbsent(outward) ? LinkDirection::INWARD : LinkDirection::OUTWARD;
			link.linked_id = JsonText(other, "id");
			link.linked_key = JsonText(other, "key");
			if (!IsId(link.linked_id) || link.linked_key.empty()) {
				return fail("names an issue without a usable id or key");
			}
			link.relation = JsonMember(link.type, IsAbsent(outward) ? "inward" : "outward");
		}
		if (!known.emplace(link.id, link.direction).second) {
			return fail_list("came with " + link.id + " twice, so another could be missing");
		}
		links.push_back(std::move(link));
	}
	out.insert(out.end(), links.begin(), links.end());
	return true;
}

} // namespace jira
} // namespace duckdb
