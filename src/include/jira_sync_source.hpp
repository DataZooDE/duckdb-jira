// What a run of jira_sync asks Jira besides the scans: who and when, which ids, and the two proofs that an issue is
// gone.
#pragma once

#include <functional>
#include <map>
#include <set>

#include "jira_catalog.hpp"
#include "jira_jql.hpp"
#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

struct SyncStart {
	shared_ptr<Site> site; //!< with the login that its secret holds now
	Myself me;
	int64_t server_time; //!< Date of the answer to /myself, which came before any other
	shared_ptr<const Metadata> metadata;
};

//! The first requests of a run: /myself, the fields, and the query if there is one. Any mistake ends here, before the
//! target is touched.
SyncStart BeginSync(ClientContext &context, const Attached &attached, const string &query, const JqlParts &parts);

//! The ids of all issues that the query lists within PROJECTS, page by page. The search can be behind.
void ListIssueIds(ClientContext &context, const SyncStart &start, const ProjectScope &scope, const JqlParts &query,
                  const std::function<void(const std::vector<std::string> &ids)> &page);

struct FoundIssue {
	string project_id, project_key;
	bool archived;
};

//! The first proof: issue/bulkfetch, without PROJECTS. Those that Jira does not bring are missing in the result; one
//! that it names in issueErrors is an error, as it is not gone.
std::map<string, FoundIssue> FetchExisting(ClientContext &context, const SyncStart &start, const vector<string> &ids);

//! The second proof: which of them the query finds within PROJECTS, 50 at a time with reconcileIssues, so without a
//! lag.
std::set<string> FindReconciled(ClientContext &context, const SyncStart &start, const ProjectScope &scope,
                                const JqlParts &query, const vector<string> &ids);

struct SeenProject {
	string key;
	bool archived;
};

//! By id: the projects that the user may browse, archived ones too.
std::map<string, SeenProject> ProjectsNow(ClientContext &context, const SyncStart &start);

} // namespace jira
} // namespace duckdb
