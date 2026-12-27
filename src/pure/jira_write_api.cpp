#include "jira_write_api.hpp"

#include <algorithm>
#include <stdexcept>

#include "jira_encode.hpp"
#include "jira_request_body.hpp"

namespace duckdb {
namespace jira {

namespace {

const char *const API = "/rest/api/3";
//! A refusal is longer than a small file, and has to arrive all the same.
const uint64_t ROOM_FOR_A_REFUSAL = 64 * 1024;

//! An issue as a part of a path: an id or a key, nothing else.
std::string Issue(const std::string &id_or_key) {
	uint64_t number;
	if (!ParseIssueId(id_or_key, number) && !IsIssueKey(id_or_key)) {
		throw std::invalid_argument("jira: not the id or key of an issue");
	}
	return id_or_key;
}

std::string ProjectId(const std::string &id) {
	uint64_t number;
	if (!ParseIssueId(id, number)) {
		throw std::invalid_argument("jira: not the id of a project");
	}
	return id;
}

std::string AttachmentId(const std::string &id) {
	uint64_t number;
	if (!ParseIssueId(id, number)) { // the same kind of number
		throw std::invalid_argument("jira: not the id of an attachment");
	}
	return id;
}

const char *Silently(bool silent, const char *first) {
	return !silent ? "" : first;
}

class CloudWrites : public WriteApi {
public:
	explicit CloudWrites(const SiteBase &base) : site(CloudApi(base)) {
	}

	Request Create(const std::string &body) const override {
		return Send("POST", "/issue/bulk", body);
	}
	Request Edit(const std::string &issue_id, const std::string &body, bool silent) const override {
		return Send("PUT", "/issue/" + Issue(issue_id) + "?returnIssue=true" + Silently(silent, "&notifyUsers=false"),
		            body);
	}
	Request Transit(const std::string &issue_id, const std::string &body) const override {
		return Send("POST", "/issue/" + Issue(issue_id) + "/transitions", body);
	}
	Request Delete(const std::string &issue_id) const override {
		return Send("DELETE", "/issue/" + Issue(issue_id), "");
	}
	Request Comment(const std::string &issue_id, const std::string &body) const override {
		return Send("POST", "/issue/" + Issue(issue_id) + "/comment", body);
	}
	Request Worklog(const std::string &issue_id, const std::string &body, bool silent) const override {
		return Send("POST", "/issue/" + Issue(issue_id) + "/worklog" + Silently(silent, "?notifyUsers=false"), body);
	}

	Request Upload(const std::string &issue_id, std::shared_ptr<const UploadBody> body) const override {
		auto request = Send("POST", "/issue/" + Issue(issue_id) + "/attachments", "");
		request.headers.push_back({"X-Atlassian-Token", "no-check"}); // Jira refuses files without it (J-198)
		request.content_type = body->ContentType();
		request.body_source_bytes = body->Size();
		request.body_source = [body](uint64_t offset, char *data, size_t size) {
			return body->Read(offset, data, size);
		};
		datazoo::http::ValidateRequest(request);
		return request;
	}

	Request UploadSettings() const override {
		return Send("GET", "/attachment/meta", "");
	}
	Request Download(const std::string &attachment_id, uint64_t max_bytes) const override {
		auto request = Send("GET", "/attachment/content/" + AttachmentId(attachment_id) + "?redirect=false", "");
		request.max_body_bytes = std::max<uint64_t>(max_bytes, ROOM_FOR_A_REFUSAL);
		return request;
	}

	Request Link(const std::string &body) const override {
		return Send("POST", "/issueLink", body);
	}

	Request LinkTypes() const override {
		return Send("GET", "/issueLinkType", "");
	}
	Request Permissions(const std::string &project_id) const override {
		return Send("GET",
		            "/mypermissions?projectId=" + ProjectId(project_id) + "&permissions=ADMINISTER_PROJECTS,ADMINISTER",
		            "");
	}
	Request Project(const std::string &project_id) const override {
		return Send("GET", "/project/" + ProjectId(project_id), "");
	}
	Request Transitions(const std::string &issue_id) const override {
		return Send("GET", "/issue/" + Issue(issue_id) + "/transitions?expand=transitions.fields", "");
	}
	Request TransitionsOf(const std::vector<std::string> &issue_ids,
	                      const std::vector<std::string> &fields) const override {
		return Reading("/issue/bulkfetch", RequestBody()
		                                       .Add("issueIdsOrKeys", issue_ids)
		                                       .Add("fields", FieldsOrId(fields))
		                                       .Add("expand", std::vector<std::string> {"transitions"}));
	}
	Request Marked(const std::vector<std::string> &issue_ids, const std::vector<std::string> &fields) const override {
		return Reading("/issue/bulkfetch", RequestBody()
		                                       .Add("issueIdsOrKeys", issue_ids)
		                                       .Add("fields", FieldsOrId(fields))
		                                       .Add("properties", std::vector<std::string> {MARKER_KEY}));
	}
	Request CreatedLately(int minutes, const std::vector<std::string> &project_ids,
	                      const std::string &page_token) const override {
		if (project_ids.empty()) {
			throw std::invalid_argument("jira: a search for created issues needs their projects");
		}
		std::string projects;
		for (auto &id : project_ids) {
			projects += (projects.empty() ? "" : ", ") + ProjectId(id);
		}
		// JQL cannot ask for a property that no app declared (J-6): the answers carry it
		RequestBody body;
		body.Add("jql", "project IN (" + projects + ") AND creator = currentUser() AND created >= \"-" +
		                    std::to_string(std::max(minutes, 1)) + "m\" ORDER BY created DESC")
		    .Add("fields", std::vector<std::string> {"summary", "project", "created"})
		    .Add("properties", std::vector<std::string> {MARKER_KEY})
		    .Add("maxResults", size_t(100));
		if (!page_token.empty()) {
			body.Add("nextPageToken", page_token);
		}
		return Reading("/search/jql", body);
	}
	Request MarkedChildren(const std::string &issue_id, bool comments, size_t start_at) const override {
		// their properties come only when they are asked for (J-49); the largest pages that Jira gives (J-43)
		return Send("GET",
		            "/issue/" + Issue(issue_id) + (comments ? "/comment" : "/worklog") + "?startAt=" +
		                std::to_string(start_at) + "&maxResults=" + (comments ? "100" : "5000") + "&expand=properties",
		            "");
	}

private:
	//! As Raw marks it: a GET may be repeated, everything else only if Jira did not take it.
	Request Send(const std::string &method, const std::string &target, const std::string &body) const {
		return site->Raw(method, API + target, body);
	}
	//! A question that is too long for a URL.
	Request Reading(const std::string &path, const RequestBody &body) const {
		auto request = Send("POST", path, body.Write());
		request.repeat = datazoo::http::Repeat::SAFE;
		return request;
	}

	std::unique_ptr<SiteApi> site;
};

} // namespace

std::unique_ptr<WriteApi> CloudWriteApi(const SiteBase &base) {
	return std::unique_ptr<WriteApi>(new CloudWrites(base));
}

} // namespace jira
} // namespace duckdb
