#include "jira_answers.hpp"

#include <algorithm>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

#include "jira_error.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

const size_t MAX_WARNING = 500;

//! Reads one answer; every function below returns false with the error set.
class Reader {
public:
	Reader(std::string who_p, std::string &error_p) : who(std::move(who_p)), error(error_p) {
	}

	bool Fail(const std::string &message) {
		error = who + ": " + message;
		return false;
	}

	bool Parse(const std::string &body, JsonDoc &doc) {
		const auto first = body.find_first_not_of(" \t\r\n");
		if (first == std::string::npos) {
			return Fail("the answer is empty");
		}
		if (body[first] == '<') {
			return Fail(DescribeError(ParseError(200, body)));
		}
		yyjson_read_err problem;
		// Without YYJSON_READ_INSITU the text is not written to.
		doc.reset(yyjson_read_opts(const_cast<char *>(body.data()), body.size(), YYJSON_READ_BIGNUM_AS_RAW, nullptr,
		                           &problem));
		return doc ? true
		           : Fail("the answer is not valid JSON (" + std::string(problem.msg) + " at byte " +
		                  std::to_string(problem.pos) + " of " + std::to_string(body.size()) + ")");
	}

	//! The member, null if there is none. A second one of the same name would be overlooked, so it is an error.
	bool Member(yyjson_val *object, const char *name, yyjson_val *&value) {
		return Single(object, name, value) || Fail("the answer has '" + std::string(name) + "' twice");
	}

	bool List(yyjson_val *root, const char *name, yyjson_val *&list) {
		return Member(root, name, list) &&
		       (yyjson_is_arr(list) || Fail("the answer has no list '" + std::string(name) + "'"));
	}

	static bool Single(yyjson_val *object, const char *name, yyjson_val *&value) {
		size_t i, n;
		yyjson_val *key, *member;
		value = nullptr;
		yyjson_obj_foreach(object, i, n, key, member) {
			if (yyjson_equals_str(key, name)) {
				if (value) {
					return false;
				}
				value = member;
			}
		}
		return true;
	}

	//! A member that must be a text and there once; empty otherwise.
	static std::string OnlyText(yyjson_val *object, const char *name) {
		yyjson_val *value;
		return Single(object, name, value) ? JsonText(value) : std::string();
	}

private:
	const std::string who;
	std::string &error;
};

bool IsId(const std::string &text) {
	uint64_t number;
	return ParseIssueId(text, number);
}

bool ReadIssueId(Reader &reader, yyjson_val *issue, std::string &id) {
	id = Reader::OnlyText(issue, "id");
	return IsId(id) || reader.Fail("an issue in the answer has no usable id");
}

//! At most MAX_WARNING bytes, not cut inside a character.
std::string Shorten(const std::string &text) {
	size_t end = 0;
	for (size_t pos = 0; pos < text.size() && pos <= MAX_WARNING;) {
		end = pos;
		uint32_t cp;
		NextCodePoint(text, pos, cp);
	}
	return text.size() <= MAX_WARNING ? text : text.substr(0, end) + "...";
}

//! Empty if there is no warning. Their shape is not measured, so what is no text is shown as it came.
std::string DescribeWarnings(yyjson_val *warnings) {
	if (!warnings || yyjson_is_null(warnings) || yyjson_is_false(warnings) ||
	    (yyjson_is_ctn(warnings) && yyjson_get_len(warnings) == 0)) {
		return "";
	}
	if (yyjson_is_str(warnings)) {
		return JsonText(warnings);
	}
	std::string texts;
	size_t i, n;
	yyjson_val *warning;
	yyjson_arr_foreach(warnings, i, n, warning) {
		const auto text = JsonText(warning);
		if (text.empty()) {
			texts.clear();
			break;
		}
		texts += (texts.empty() ? "" : " ") + text;
	}
	if (!texts.empty()) {
		return texts;
	}
	std::unique_ptr<char, void (*)(void *)> json(yyjson_val_write(warnings, YYJSON_WRITE_NOFLAG, nullptr), std::free);
	return json ? json.get() : "unreadable";
}

//! Whether the issue may be shown. Only its own values count: the filter of a search can use an older state.
bool CheckProject(Reader &reader, yyjson_val *issue, const std::string &id, const ProjectScope &scope, bool &inside) {
	inside = true;
	if (scope.ids.empty() && scope.keys.empty()) {
		return true;
	}
	yyjson_val *fields, *project;
	if (Reader::Single(issue, "fields", fields) && Reader::Single(fields, "project", project)) {
		const auto project_id = Reader::OnlyText(project, "id");
		if (IsId(project_id)) {
			inside = scope.Allows(project_id);
			return true;
		}
	}
	return reader.Fail("issue " + id + " came without its project, so PROJECTS cannot be checked");
}

std::string UpperCase(std::string key) {
	std::transform(key.begin(), key.end(), key.begin(),
	               [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
	return key;
}

} // namespace

bool ReadListedPage(const std::string &body, ListedPage &out, std::string &error) {
	Reader reader("Jira's search", error);
	ListedPage listed;
	yyjson_val *issues, *token, *is_last, *warnings;
	if (!reader.Parse(body, listed.doc)) {
		return false;
	}
	auto root = JsonRoot(listed.doc);
	if (!reader.List(root, "issues", issues) || !reader.Member(root, "nextPageToken", token) ||
	    !reader.Member(root, "isLast", is_last) || !reader.Member(root, "warnings", warnings)) {
		return false;
	}
	const auto warning = DescribeWarnings(warnings);
	if (!warning.empty()) {
		error = "Jira's search gave a warning, so its result may be incomplete: " + Shorten(warning);
		return false;
	}
	if (token && !yyjson_is_null(token) && !yyjson_is_str(token)) {
		return reader.Fail("'nextPageToken' is not a text");
	}
	if (is_last && !yyjson_is_null(is_last) && !yyjson_is_bool(is_last)) {
		return reader.Fail("'isLast' is neither true nor false");
	}
	size_t i, n;
	yyjson_val *issue;
	yyjson_arr_foreach(issues, i, n, issue) {
		std::string id;
		if (!ReadIssueId(reader, issue, id)) {
			return false;
		}
		listed.ids.push_back(std::move(id));
		listed.issues.push_back(issue);
	}
	auto &page = listed.page;
	page.next_token = JsonText(token);
	page.has_is_last = yyjson_is_bool(is_last);
	page.is_last = yyjson_is_true(is_last);
	page.rows = listed.ids.size();
	if (page.rows > 0) {
		page.first_id = listed.ids.front();
		page.last_id = listed.ids.back();
	}
	out = std::move(listed);
	return true;
}

bool ReadFetchedPage(std::string &&body, const std::vector<std::string> &asked, Asked how, const ProjectScope &scope,
                     FetchedPage &out, std::string &error) {
	Reader reader("Jira's issue/bulkfetch", error);
	FetchedPage page;
	const bool parsed = reader.Parse(body, page.doc);
	std::string().swap(body); // yyjson has a copy
	yyjson_val *issues, *failures;
	if (!parsed || !reader.List(JsonRoot(page.doc), "issues", issues) ||
	    !reader.List(JsonRoot(page.doc), "issueErrors", failures)) {
		return false;
	}
	const bool by_id = how == Asked::IDS;
	std::unordered_map<std::string, size_t> places; // of what was asked for, each once
	for (auto &a : asked) {
		places.emplace(by_id ? a : UpperCase(a), places.size());
	}
	std::unordered_set<std::string> named;
	const auto check_asked = [&](const std::string &id, bool first) {
		if (by_id && places.count(id) == 0) {
			return reader.Fail("the answer names issue " + id + ", which was not asked for");
		}
		return !by_id || first || reader.Fail("the answer names issue " + id + " twice");
	};

	page.issues.resize(by_id ? places.size() : 0, nullptr);
	size_t i, n;
	yyjson_val *entry;
	yyjson_arr_foreach(issues, i, n, entry) {
		std::string id;
		if (!ReadIssueId(reader, entry, id)) {
			return false;
		}
		const bool first = named.insert(id).second;
		if (!check_asked(id, first)) {
			return false;
		}
		if (Reader::OnlyText(entry, "key").empty()) {
			return reader.Fail("issue " + id + " came without a usable key");
		}
		bool inside;
		if (!CheckProject(reader, entry, id, scope, inside)) {
			return false;
		}
		yyjson_val *fields;
		if (JsonMember(entry, "fields") && (!Reader::Single(entry, "fields", fields) || !yyjson_is_obj(fields))) {
			return reader.Fail("issue " + id + " came with fields that cannot be read");
		}
		if (!first) {
			continue;
		}
		if (!inside) {
			page.outside++;
		} else if (by_id) {
			page.issues[places[id]] = entry;
		} else {
			page.issues.push_back(entry);
		}
	}
	std::vector<bool> missing; // not among the issues that are shown; by place
	if (by_id && std::find(page.issues.begin(), page.issues.end(), nullptr) != page.issues.end()) {
		for (auto issue : page.issues) {
			missing.push_back(!issue);
		}
	}
	page.issues.erase(std::remove(page.issues.begin(), page.issues.end(), nullptr), page.issues.end());

	yyjson_arr_foreach(failures, i, n, entry) {
		const auto id = Reader::OnlyText(entry, "id");
		if (!IsId(id) && (by_id || !IsIssueKey(id))) {
			return reader.Fail("an entry of 'issueErrors' has no usable id");
		}
		const bool first = named.insert(by_id ? id : UpperCase(id)).second;
		if (!check_asked(id, first)) {
			return false;
		}
		if (first) {
			page.again.push_back(id);
			if (by_id) {
				missing[places[id]] = false; // it is asked for again
			}
			page.why = page.why.empty() ? JsonText(entry, "errorMessage") : page.why;
		}
	}
	if (!page.again.empty() && page.why.empty()) {
		page.why = "Jira gave no reason";
	}
	if (named.size() > places.size()) {
		return reader.Fail("the answer names more issues than were asked for");
	}
	page.gone = places.size() - named.size();
	for (size_t at = 0; !missing.empty() && at < asked.size(); at++) {
		const auto place = places[asked[at]];
		if (missing[place]) {
			missing[place] = false; // it can be asked for twice
			page.unread.push_back(asked[at]);
		}
	}
	out = std::move(page);
	return true;
}

} // namespace jira
} // namespace duckdb
