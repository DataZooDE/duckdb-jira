// The requests of Jira's REST API: the only place that knows paths. No DuckDB, no sockets.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "datazoo/http/request.hpp"

#include "jira_gateway.hpp"

namespace duckdb {
namespace jira {

using datazoo::http::Origin;
using datazoo::http::Request;

enum class SiteList { STATUSES, ISSUE_TYPES, PRIORITIES, RESOLUTIONS, PROJECTS, USERS, BOARDS };

struct SearchRequest {
	std::string jql, token;
	std::vector<std::string> fields, reconcile;
	size_t max = 5000;
};

//! Reads are marked Repeat::SAFE.
class SiteApi {
public:
	virtual ~SiteApi() = default;
	virtual Request Myself() const = 0;
	virtual Request Fields() const = 0;
	virtual Request List(SiteList what, size_t start_at) const = 0;
	//! Without pages the list comes whole, as a plain array.
	virtual bool HasPages(SiteList what) const = 0;
	virtual Request Search(const SearchRequest &search) const = 0;
	virtual Request Fetch(const std::vector<std::string> &ids_or_keys,
	                      const std::vector<std::string> &fields) const = 0;
	virtual Request CheckJql(const std::vector<std::string> &queries) const = 0;
	virtual Request Count(const std::string &jql) const = 0;
	virtual Request OfProject(const std::string &project_id, bool versions, size_t start_at) const = 0; // or components
	virtual Request Sprints(const std::string &board_id, size_t start_at) const = 0;
	virtual Request OfIssue(const std::string &issue_id, bool comments, size_t start_at) const = 0; // or worklogs
	virtual Request Changelogs(const std::vector<std::string> &issue_ids, const std::vector<std::string> &field_ids,
	                           const std::string &token) const = 0;
	//! Projects whose issues the user may see, archived ones too; List(PROJECTS) also has those that he may only
	//! administer (J-77).
	virtual Request ProjectsToBrowse(size_t start_at) const = 0;
	//! The bytes of a file, from the site itself: it would send us to another host without redirect=false (J-193).
	virtual Request AttachmentContent(const std::string &attachment_id) const = 0;
	virtual Request Raw(const std::string &method, const std::string &path, const std::string &body) const = 0;
};

std::unique_ptr<SiteApi> CloudApi(const SiteBase &base);

} // namespace jira
} // namespace duckdb
