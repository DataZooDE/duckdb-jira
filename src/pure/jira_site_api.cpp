#include "jira_site_api.hpp"

#include <algorithm>
#include <cstdlib>
#include <new>
#include <stdexcept>

#include "jira_ids.hpp"
#include "jira_json.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

const char *const API = "/rest/api/3";
const char *const AGILE = "/rest/agile/1.0";

//! A JSON object as the body of a request.
class Body {
public:
	Body() : doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free) {
		if (!doc) {
			throw std::bad_alloc();
		}
		root = yyjson_mut_obj(doc.get());
		yyjson_mut_doc_set_root(doc.get(), root);
	}
	Body &Add(const char *name, const std::string &text) {
		Done(yyjson_mut_obj_add_val(doc.get(), root, name, Text(text)));
		return *this;
	}
	Body &Add(const char *name, size_t number) {
		Done(yyjson_mut_obj_add_uint(doc.get(), root, name, number));
		return *this;
	}
	Body &Add(const char *name, const std::vector<std::string> &texts) {
		auto list = yyjson_mut_obj_add_arr(doc.get(), root, name);
		for (auto &text : texts) {
			Done(yyjson_mut_arr_append(list, Text(text)));
		}
		return *this;
	}
	Body &AddIds(const char *name, const std::vector<std::string> &ids) {
		auto list = yyjson_mut_obj_add_arr(doc.get(), root, name);
		for (auto &id : ids) {
			uint64_t number;
			if (!ParseIssueId(id, number)) {
				throw std::invalid_argument("jira: an issue id is not a number");
			}
			Done(yyjson_mut_arr_add_uint(doc.get(), list, number));
		}
		return *this;
	}
	std::string Write() const {
		size_t size = 0;
		std::unique_ptr<char, decltype(&std::free)> text(yyjson_mut_write(doc.get(), 0, &size), std::free);
		if (!text) { // never an empty body instead: Jira could take it for a question without conditions
			throw std::invalid_argument("jira: a text for a request is not valid UTF-8");
		}
		return std::string(text.get(), size);
	}

private:
	//! yyjson says false without memory; the request would ask for something else.
	static void Done(bool added) {
		if (!added) {
			throw std::bad_alloc();
		}
	}
	yyjson_mut_val *Text(const std::string &text) {
		return yyjson_mut_strncpy(doc.get(), text.data(), text.size());
	}

	std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc;
	yyjson_mut_val *root;
};

//! An id or key as a part of a path. Refused rather than encoded: ".." means the same in every encoding.
std::string Part(const std::string &id) {
	const bool plain = !id.empty() && std::all_of(id.begin(), id.end(), [](char c) {
		return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
	});
	if (!plain) {
		throw std::invalid_argument("jira: not an id or key: only letters, digits, '-' and '_' can stand in a path");
	}
	return id;
}

std::string Page(size_t start_at, size_t max) {
	return "?startAt=" + std::to_string(start_at) + "&maxResults=" + std::to_string(max);
}

//! Without any, a search brings ids and bulkfetch all fields: so ids are asked for by name.
std::vector<std::string> FieldsOrId(const std::vector<std::string> &fields) {
	return fields.empty() ? std::vector<std::string> {"id"} : fields;
}

class Cloud : public SiteApi {
public:
	explicit Cloud(Origin origin_p) : origin(std::move(origin_p)) {
	}

	Request Myself() const override {
		return Get(std::string(API) + "/myself");
	}
	Request Fields() const override {
		return Get(std::string(API) + "/field");
	}
	Request List(SiteList what, size_t start_at) const override {
		switch (what) {
		case SiteList::STATUSES:
			return Whole("/status", start_at);
		case SiteList::ISSUE_TYPES:
			return Whole("/issuetype", start_at);
		case SiteList::PRIORITIES:
			return Get(API + ("/priority/search" + Page(start_at, 50)));
		case SiteList::RESOLUTIONS:
			return Get(API + ("/resolution/search" + Page(start_at, 50)));
		case SiteList::PROJECTS:
			return Get(API + ("/project/search" + Page(start_at, 100) + "&expand=lead"));
		case SiteList::USERS:
			return Get(API + ("/users/search" + Page(start_at, 1000)));
		case SiteList::BOARDS:
			return Get(AGILE + ("/board" + Page(start_at, 50)));
		}
		throw std::logic_error("jira: an unknown list");
	}
	Request Search(const SearchRequest &search) const override {
		Body body;
		body.Add("jql", search.jql).Add("maxResults", search.max).Add("fields", FieldsOrId(search.fields));
		if (!search.token.empty()) {
			body.Add("nextPageToken", search.token);
		}
		if (!search.reconcile.empty()) {
			body.AddIds("reconcileIssues", search.reconcile);
		}
		return ReadingPost("/search/jql", body);
	}
	Request Fetch(const std::vector<std::string> &ids_or_keys, const std::vector<std::string> &fields) const override {
		return ReadingPost("/issue/bulkfetch",
		                   Body().Add("issueIdsOrKeys", ids_or_keys).Add("fields", FieldsOrId(fields)));
	}
	Request CheckJql(const std::vector<std::string> &queries) const override {
		return ReadingPost("/jql/parse?validation=strict", Body().Add("queries", queries));
	}
	Request Count(const std::string &jql) const override {
		return ReadingPost("/search/approximate-count", Body().Add("jql", jql));
	}
	Request OfProject(const std::string &project_id, bool versions, size_t start_at) const override {
		return Get(API + ("/project/" + Part(project_id)) + (versions ? "/version" : "/component") +
		           Page(start_at, 50));
	}
	Request Sprints(const std::string &board_id, size_t start_at) const override {
		return Get(AGILE + ("/board/" + Part(board_id)) + "/sprint" + Page(start_at, 50));
	}
	Request OfIssue(const std::string &issue_id, bool comments, size_t start_at) const override {
		// the largest pages that Jira gives (J-43)
		return Get(API + ("/issue/" + Part(issue_id)) +
		           (comments ? "/comment" + Page(start_at, 100) : "/worklog" + Page(start_at, 5000)));
	}
	Request Changelogs(const std::vector<std::string> &issue_ids, const std::vector<std::string> &field_ids,
	                   const std::string &token) const override {
		Body body;
		body.Add("issueIdsOrKeys", issue_ids);
		if (!field_ids.empty()) {
			body.Add("fieldIds", field_ids);
		}
		if (!token.empty()) {
			body.Add("nextPageToken", token);
		}
		return ReadingPost("/changelog/bulkfetch", body);
	}
	Request Raw(const std::string &method, const std::string &path, const std::string &body) const override {
		auto request = Request::Make(method, {origin, path});
		request.headers = {{"Accept", "application/json"}};
		if (!body.empty()) {
			request.body = body;
			request.content_type = "application/json";
		}
		ValidateRequest(request);
		return request;
	}

private:
	Request Get(const std::string &target) const {
		return Raw("GET", target, "");
	}
	//! A list without pages. A second page would be the first one again, for ever.
	Request Whole(const std::string &path, size_t start_at) const {
		if (start_at > 0) {
			throw std::logic_error("jira: " + path + " has no pages");
		}
		return Get(API + path);
	}
	//! A question that is too long for a URL.
	Request ReadingPost(const std::string &path, const Body &body) const {
		auto request = Raw("POST", API + path, body.Write());
		request.repeat = datazoo::http::Repeat::SAFE;
		return request;
	}

	Origin origin;
};

} // namespace

std::unique_ptr<SiteApi> CloudApi(const Origin &origin) {
	return std::unique_ptr<SiteApi>(new Cloud(origin));
}

} // namespace jira
} // namespace duckdb
