#include "jira_request_rules.hpp"

#include <stdexcept>
#include <vector>

#include "jira_ids.hpp"

namespace duckdb {
namespace jira {

namespace {

struct Allowed {
	const char *method;
	//! Under /rest/api/3/ unless it starts with a '/'. {issue}: one id or key; {id}: one id; {name}: any one segment.
	const char *path;
};

//! The POSTs that only read.
const Allowed READS[] = {{"POST", "search/jql"},
                         {"POST", "search/approximate-count"},
                         {"POST", "issue/bulkfetch"},
                         {"POST", "changelog/bulkfetch"},
                         {"POST", "issue/{issue}/changelog/list"},
                         {"POST", "comment/list"},
                         {"POST", "worklog/list"},
                         {"POST", "issue/watching"},
                         {"POST", "jql/parse"},
                         {"POST", "jql/match"},
                         {"POST", "jql/autocompletedata"},
                         {"POST", "permissions/check"},
                         {"POST", "permissions/project"}};

//! What adds or changes one record. By method, not by path alone: POST .../worklog/move moves worklogs, where
//! PUT .../worklog/{id} changes one.
const Allowed WRITES[] = {{"POST", "issue"},
                          {"POST", "issue/bulk"},
                          {"PUT", "issue/{issue}"},
                          {"PUT", "issue/{issue}/assignee"},
                          {"POST", "issue/{issue}/comment"},
                          {"PUT", "issue/{issue}/comment/{id}"},
                          {"POST", "issue/{issue}/transitions"},
                          {"POST", "issue/{issue}/watchers"},
                          {"POST", "issue/{issue}/votes"},
                          {"POST", "issue/{issue}/worklog"},
                          {"PUT", "issue/{issue}/worklog/{id}"},
                          {"POST", "issue/{issue}/remotelink"},
                          {"PUT", "issue/{issue}/remotelink/{id}"},
                          {"PUT", "issue/{issue}/properties/{name}"},
                          {"POST", "issueLink"},
                          {"POST", "version"},
                          {"PUT", "version/{id}"},
                          {"POST", "version/{id}/move"},
                          {"POST", "component"},
                          {"PUT", "component/{id}"},
                          {"POST", "/rest/agile/1.0/sprint"},
                          {"POST", "/rest/agile/1.0/sprint/{id}"},
                          {"PUT", "/rest/agile/1.0/sprint/{id}"},
                          {"POST", "/rest/agile/1.0/sprint/{id}/issue"},
                          {"POST", "/rest/agile/1.0/backlog/issue"}};

std::vector<std::string> Segments(const std::string &path) {
	std::vector<std::string> out;
	for (size_t from = 0;;) {
		const auto to = path.find('/', from);
		out.push_back(path.substr(from, to - from));
		if (to == std::string::npos) {
			return out;
		}
		from = to + 1;
	}
}

bool SegmentFits(const std::string &pattern, const std::string &segment) {
	uint64_t id;
	if (pattern == "{issue}") {
		return ParseIssueId(segment, id) || IsIssueKey(segment);
	}
	if (pattern == "{id}") {
		return ParseIssueId(segment, id);
	}
	if (pattern == "{name}") {
		return !segment.empty();
	}
	return segment == pattern;
}

bool PathFits(const std::string &pattern, const std::string &path) {
	const auto wanted = Segments(pattern[0] == '/' ? pattern : "/rest/api/3/" + pattern);
	const auto given = Segments(path);
	if (wanted.size() != given.size()) {
		return false;
	}
	for (size_t i = 0; i < wanted.size(); i++) {
		if (!SegmentFits(wanted[i], given[i])) {
			return false;
		}
	}
	return true;
}

template <size_t N>
bool Listed(const Allowed (&list)[N], const std::string &method, const std::string &path) {
	for (auto &entry : list) {
		if (method == entry.method && PathFits(entry.path, path)) {
			return true;
		}
	}
	return false;
}

int HexValue(char c) {
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

} // namespace

std::string PathMistake(const std::string &path) {
	if (path.find("://") != std::string::npos) {
		return "give the path on the site, not a URL: it starts with /rest/";
	}
	if (path.find('?') != std::string::npos) {
		return "put the query string into params := MAP {'name': 'value'}; the values are encoded for you";
	}
	if (path.compare(0, 6, "/rest/") != 0) {
		return "the path must start with /rest/, as in /rest/api/3/myself";
	}
	// only what every server and proxy takes as it stands
	for (auto c : path) {
		const auto byte = static_cast<unsigned char>(c);
		if (byte <= ' ' || byte >= 0x7f || c == '\\' || c == '#') {
			return "the path must not contain spaces, control characters, non-ASCII characters, '\\' or '#': encode "
			       "them, as in %20";
		}
	}
	std::string lower = path;
	for (auto &c : lower) {
		c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	}
	// "/." covers "." and ".." segments, ';' starts a path parameter that a Java server cuts off
	for (auto bad : {"//", "/.", ";", "%2e", "%2f", "%5c", "%25", "%3b"}) {
		if (lower.find(bad) != std::string::npos) {
			return std::string("the path must not contain ") + bad +
			       ": a server could read it as another path than the one written";
		}
	}
	for (auto at = path.find('%'); at != std::string::npos; at = path.find('%', at + 1)) {
		const int high = at + 2 < path.size() ? HexValue(path[at + 1]) : -1;
		const int low = at + 2 < path.size() ? HexValue(path[at + 2]) : -1;
		if (high < 0 || low < 0) {
			return "the path has a % that two hex digits do not follow";
		}
		if (high * 16 + low < 0x20 || high * 16 + low == 0x7f) {
			return "the path must not contain encoded control characters";
		}
	}
	return "";
}

bool MaySend(Access access, const std::string &method, const std::string &path) {
	if (!PathMistake(path).empty()) {
		return false;
	}
	if (method == "GET") {
		return true;
	}
	if (method == "DELETE") {
		return access == Access::ALLOW_DELETE;
	}
	if (method != "POST" && method != "PUT") {
		return false;
	}
	return access == Access::ALLOW_DELETE || Listed(READS, method, path) ||
	       (access == Access::WRITABLE && Listed(WRITES, method, path));
}

//! Until package 5 of docs/design/writes.md: nothing calls it yet.
std::string BodyMistake(const std::string &, const std::string &, const std::string &) {
	throw std::logic_error("jira: not built yet: package 5");
}

} // namespace jira
} // namespace duckdb
