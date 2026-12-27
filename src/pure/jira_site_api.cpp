#include "jira_site_api.hpp"

#include <algorithm>
#include <stdexcept>

#include "jira_request_body.hpp"

namespace duckdb {
namespace jira {

namespace {

const char *const API = "/rest/api/3";
const char *const AGILE = "/rest/agile/1.0";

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

class Cloud : public SiteApi {
public:
	explicit Cloud(SiteBase base_p) : base(std::move(base_p)) {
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
			// behind the gateway the search is for administrators; the deprecated list is not (J-192)
			return HasPages(what) ? Get(API + ("/priority/search" + Page(start_at, 50))) : Whole("/priority", start_at);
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
	bool HasPages(SiteList what) const override {
		return what != SiteList::STATUSES && what != SiteList::ISSUE_TYPES &&
		       (what != SiteList::PRIORITIES || base.prefix.empty());
	}
	Request Search(const SearchRequest &search) const override {
		RequestBody body;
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
		                   RequestBody().Add("issueIdsOrKeys", ids_or_keys).Add("fields", FieldsOrId(fields)));
	}
	Request CheckJql(const std::vector<std::string> &queries) const override {
		return ReadingPost("/jql/parse?validation=strict", RequestBody().Add("queries", queries));
	}
	Request Count(const std::string &jql) const override {
		return ReadingPost("/search/approximate-count", RequestBody().Add("jql", jql));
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
		RequestBody body;
		body.Add("issueIdsOrKeys", issue_ids);
		if (!field_ids.empty()) {
			body.Add("fieldIds", field_ids);
		}
		if (!token.empty()) {
			body.Add("nextPageToken", token);
		}
		return ReadingPost("/changelog/bulkfetch", body);
	}
	Request ProjectsToBrowse(size_t start_at) const override {
		return Get(API + ("/project/search" + Page(start_at, 100)) + "&status=live&status=archived&action=browse");
	}
	Request AttachmentContent(const std::string &attachment_id) const override {
		return Get(API + ("/attachment/content/" + Part(attachment_id)) + "?redirect=false");
	}
	Request Raw(const std::string &method, const std::string &path, const std::string &body) const override {
		// without its slash a path would go on in the cloud id
		if (!base.prefix.empty() && (path.empty() || path[0] != '/')) {
			throw std::invalid_argument("jira: a path starts with a slash");
		}
		auto request = Request::Make(method, {base.origin, base.prefix + path});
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
	Request ReadingPost(const std::string &path, const RequestBody &body) const {
		auto request = Raw("POST", API + path, body.Write());
		request.repeat = datazoo::http::Repeat::SAFE;
		return request;
	}

	const SiteBase base;
};

} // namespace

std::unique_ptr<SiteApi> CloudApi(const SiteBase &base) {
	return std::unique_ptr<SiteApi>(new Cloud(base));
}

} // namespace jira
} // namespace duckdb
