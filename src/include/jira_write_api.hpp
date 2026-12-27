// The requests that change Jira, and the reads that only a COMMIT needs: beside jira_site_api.hpp the only place that
// knows paths. No DuckDB, no sockets.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "jira_site_api.hpp"
#include "jira_upload.hpp"

namespace duckdb {
namespace jira {

//! Bodies come from jira_encode.hpp. What changes something is never marked as repeatable.
class WriteApi {
public:
	virtual ~WriteApi() = default;
	virtual Request Create(const std::string &body) const = 0;
	//! With returnIssue=true. silent: notifyUsers=false.
	virtual Request Edit(const std::string &issue_id, const std::string &body, bool silent) const = 0;
	virtual Request Transit(const std::string &issue_id, const std::string &body) const = 0;
	//! Never with deleteSubtasks.
	virtual Request Delete(const std::string &issue_id) const = 0;
	virtual Request Comment(const std::string &issue_id, const std::string &body) const = 0;
	virtual Request Worklog(const std::string &issue_id, const std::string &body, bool silent) const = 0;

	//! One file. The request keeps the body alive; a repeat reads it from its start.
	virtual Request Upload(const std::string &issue_id, std::shared_ptr<const UploadBody> body) const = 0;
	//! Whether the site takes files, and how large one may be.
	virtual Request UploadSettings() const = 0;
	//! The bytes of a file, from the site itself: without redirect=false Jira names another host (J-193). More than
	//! `max_bytes` is an error; 0 is an empty file.
	virtual Request Download(const std::string &attachment_id, uint64_t max_bytes) const = 0;

	virtual Request Link(const std::string &body) const = 0;

	virtual Request LinkTypes() const = 0;
	virtual Request Permissions(const std::string &project_id) const = 0;
	virtual Request Project(const std::string &project_id) const = 0;
	//! Of one issue, with their fields.
	virtual Request Transitions(const std::string &issue_id) const = 0;
	//! Of up to 100 issues, without the fields of the transitions.
	virtual Request TransitionsOf(const std::vector<std::string> &issue_ids,
	                              const std::vector<std::string> &fields) const = 0;
	//! bulkfetch with the marker.
	virtual Request Marked(const std::vector<std::string> &issue_ids, const std::vector<std::string> &fields) const = 0;
	//! What the login created in these projects in the last minutes, with the marker, newest first.
	virtual Request CreatedLately(int minutes, const std::vector<std::string> &project_ids,
	                              const std::string &page_token) const = 0;
	//! Comments or worklogs with the marker.
	virtual Request MarkedChildren(const std::string &issue_id, bool comments, size_t start_at) const = 0;
};

std::unique_ptr<WriteApi> CloudWriteApi(const SiteBase &base);

} // namespace jira
} // namespace duckdb
