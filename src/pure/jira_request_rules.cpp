#include "jira_request_rules.hpp"

#include <set>
#include <vector>

#include "jira_ids.hpp"
#include "jira_json.hpp"

using namespace duckdb_yyjson; // NOLINT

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

//! Fields whose entries are records of their own: taking one away, or replacing them, deletes it.
const char *const RECORDS[] = {"comment", "worklog", "issuelinks", "attachment"};

std::string Lower(std::string text) {
	for (auto &c : text) {
		c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	}
	return text;
}

bool IsRecord(const std::string &field) {
	for (auto record : RECORDS) {
		if (field == record) {
			return true;
		}
	}
	return false;
}

//! [{"add": ...}, ...] and nothing else.
bool OnlyAdds(yyjson_val *operations) {
	if (!yyjson_is_arr(operations)) {
		return false;
	}
	size_t i, n, j, m;
	yyjson_val *operation, *verb, *value;
	yyjson_arr_foreach(operations, i, n, operation) {
		if (!yyjson_is_obj(operation)) {
			return false;
		}
		yyjson_obj_foreach(operation, j, m, verb, value) {
			if (JsonText(verb) != "add") {
				return false;
			}
		}
	}
	return true;
}

//! What a member named `update` or `fields` would remove or replace; empty if nothing.
std::string Removes(const std::string &member, yyjson_val *content, bool at_root) {
	if (member != "update" && member != "fields") {
		return "";
	}
	if (!yyjson_is_obj(content)) {
		// further down, Jira reads no such member
		return !at_root || yyjson_is_null(content)
		           ? ""
		           : member + " is not an object, so it cannot be seen whether it removes something";
	}
	size_t i, n;
	yyjson_val *key, *value;
	yyjson_obj_foreach(content, i, n, key, value) {
		const auto field = Lower(JsonText(key));
		if (!IsRecord(field)) {
			continue;
		}
		if (member == "fields") {
			return "fields." + field + " replaces what is there; add with update." + field;
		}
		if (!OnlyAdds(value)) {
			return "update." + field + " may only add: anything else removes or replaces what is there";
		}
	}
	return "";
}

//! Reads the whole body; without recursion, as it can be nested to any depth. `issue`: it changes an issue that exists.
std::string DocumentMistake(yyjson_val *root, bool issue) {
	std::string removes;
	std::vector<yyjson_val *> open {root};
	while (!open.empty()) {
		const auto value = open.back();
		open.pop_back();
		size_t i, n;
		yyjson_val *key, *content;
		if (yyjson_is_arr(value)) {
			yyjson_arr_foreach(value, i, n, content) {
				open.push_back(content);
			}
		} else if (yyjson_is_obj(value)) {
			std::set<std::string> keys;
			yyjson_obj_foreach(value, i, n, key, content) {
				const auto name = JsonText(key); // decoded: an escaped key is the same key
				if (!keys.insert(name).second) {
					return "the body names '" + name + "' twice, and Jira may read the other one";
				}
				if (issue && removes.empty()) {
					removes = Removes(Lower(name), content, value == root);
				}
				open.push_back(content);
			}
		}
	}
	return removes;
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

std::string BodyMistake(const std::string &method, const std::string &path, const std::string &body) {
	// GET and DELETE are decided by their method, and the listed reads change nothing
	if ((method != "POST" && method != "PUT") || Listed(READS, method, path) || body.empty()) {
		return "";
	}
	const auto doc = ReadJson(body);
	if (!doc) {
		return "the body is not valid JSON, so it cannot be seen whether it removes something";
	}
	const bool issue = (method == "PUT" && PathFits("issue/{issue}", path)) ||
	                   (method == "POST" && PathFits("issue/{issue}/transitions", path));
	return DocumentMistake(JsonRoot(doc), issue);
}

std::string Refusal(Access access, const std::string &method, const std::string &path, const std::string &body,
                    const Refusing &refusing) {
	const bool destructive = !MaySend(Access::WRITABLE, method, path);
	const auto mistake = access == Access::ALLOW_DELETE ? std::string() : BodyMistake(method, path, body);
	if (MaySend(access, method, path) && mistake.empty()) {
		return "";
	}
	const auto request = "jira_request: " + method + " " + path;
	const std::string harm = " can delete or replace records, or is not known to be harmless. ";
	if (!refusing.not_built.empty()) {
		return method == "DELETE" || !destructive
		           ? refusing.not_built
		           : request + harm + "Writing to Jira is not built yet, so this version cannot send it";
	}
	// the ATTACH that is offered is one that sends it: no advice that ends in the next error
	const auto with_delete = "It needs a catalog with ALLOW_DELETE: " + refusing.attach_delete;
	if (destructive) {
		return method == "DELETE" ? "'" + refusing.catalog +
		                                "' does not allow deletes. To delete issues, attach the site once more: " +
		                                refusing.attach_delete
		                          : request + harm + with_delete;
	}
	if (!mistake.empty()) {
		return request + ": " + mistake + ". " + with_delete;
	}
	return "'" + refusing.catalog +
	       "' is attached read-only. To change issues, attach the site once more for writing: " + refusing.attach_write;
}

bool MayHaveChanged(int status, bool json, bool html, bool login_refused) {
	if (status >= 400 && status < 500 && !html) {
		if (login_refused || status == 401 || status == 429) {
			return false;
		}
		if (json &&
		    (status == 400 || status == 403 || status == 404 || status == 409 || status == 413 || status == 422)) {
			return false;
		}
	}
	return true;
}

namespace {

const char *const LOOK = "The change may have been made: look before you run it again";

} // namespace

std::string MaybeMade(const std::string &error) {
	return error + (!error.empty() && error.back() == '.' ? " " : ". ") + LOOK;
}

std::string LostText(const std::string &method, const std::string &path, const std::string &cause) {
	return MaybeMade("Jira did not answer " + method + " " + path + ": " + cause);
}

std::string NotSentText(const std::string &method, const std::string &path, const std::string &cause) {
	return "jira_request: " + method + " " + path + " was not sent, so nothing changed: " + cause;
}

std::string ChangedIssue(const std::string &method, const std::string &path, const std::string &answer) {
	const auto parts = Segments(path);
	// "", "rest", "api" or "agile", the version, "issue", the issue, ...
	if (parts.size() < 6 || !parts[0].empty() || parts[1] != "rest" || parts[4] != "issue") {
		return "";
	}
	const bool api = parts[2] == "api" && (parts[3] == "2" || parts[3] == "3" || parts[3] == "latest");
	if (!api && !(parts[2] == "agile" && parts[3] == "1.0")) {
		return "";
	}
	auto issue = parts[5];
	uint64_t id;
	if (!ParseIssueId(issue, id)) {
		if (!IsIssueKey(issue)) {
			return "";
		}
		for (auto &c : issue) {
			c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
		}
	}
	// only an edit of the issue itself answers with the issue; what stands under it answers with ids of its own
	if (method != "PUT" || parts.size() != 6) {
		return issue;
	}
	const auto doc = ReadJson(answer);
	if (!doc) {
		return issue;
	}
	const auto root = JsonRoot(doc);
	const auto answered = JsonText(root, "id");
	auto key = JsonText(root, "key");
	for (auto &c : key) {
		c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
	}
	return ParseIssueId(answered, id) && (answered == issue || key == issue) ? answered : issue;
}

} // namespace jira
} // namespace duckdb
