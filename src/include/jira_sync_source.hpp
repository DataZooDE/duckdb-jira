// What a run of jira_sync asks Jira besides the scans: who and when, which ids, and the two proofs that an issue is
// gone.
//
// Every answer must name the user who began the run (X-AACCOUNTID, J-45): Jira answers a login that stopped working
// with fewer issues, or none. An answer for somebody else or for nobody is an error, and so is one that cannot be read
// completely; none of them is ever reported as issues that are not there. All of it is cancelled with the query of
// `context`, and only reads are sent, so every request may be repeated.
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
	//! /myself named the user in its header. If it did not, a proxy takes the header away; then /myself is asked again
	//! after the last answer of each function below.
	bool names_user = false;
	int64_t server_time = 0; //!< Date of the answer to /myself, which came before any other
	shared_ptr<const Metadata> metadata;
};

//! The first requests of a run: /myself, the fields, and the query if there is one. Any mistake ends here, before the
//! target is touched. The query is checked as CheckJql does, so `parts` is SplitJql(query).
SyncStart BeginSync(ClientContext &context, const Attached &attached, const string &query, const JqlParts &parts);

//! The ids of all issues that the query lists within PROJECTS, page by page. The search can be behind. Each id
//! once, no empty page. Only when this returns are the ids complete and of the right user: before that they may be
//! stored, but nothing may be concluded from them.
void ListIssueIds(ClientContext &context, const SyncStart &start, const ProjectScope &scope, const JqlParts &query,
                  const std::function<void(const std::vector<std::string> &ids)> &page);

struct FoundIssue {
	string project_id, project_key;
	bool archived;   //!< the issue itself; whether its project is, ProjectsNow says
	int64_t updated; //!< NO_TIME if Jira did not say it
};

//! The first proof: issue/bulkfetch, without PROJECTS. Those that Jira does not bring are missing in the result. One
//! that it names in issueErrors is not gone: it is asked for three times, then it is an error.
std::map<string, FoundIssue> FetchExisting(ClientContext &context, const SyncStart &start, const vector<string> &ids);

//! The second proof: which of them the query finds within PROJECTS, 50 at a time with reconcileIssues, so without a
//! lag. A query that Jira cannot resolve any more finds nothing (J-6): ask CheckJql again before believing that issues
//! left it.
std::set<string> FindReconciled(ClientContext &context, const SyncStart &start, const ProjectScope &scope,
                                const JqlParts &query, const vector<string> &ids);

struct SeenProject {
	string key;
	bool archived;
};

//! By id: the projects that the user may browse, archived ones too. One that is missing was deleted, or is hidden from
//! this user: Jira does not tell which. To be asked after the two proofs, so that a project that was hidden while they
//! ran is seen as such.
std::map<string, SeenProject> ProjectsNow(ClientContext &context, const SyncStart &start);

} // namespace jira
} // namespace duckdb
