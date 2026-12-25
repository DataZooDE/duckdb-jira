#include "jira_sync_source.hpp"

#include "jira_issue_fetch.hpp"
#include "jira_jql_check.hpp"
#include "jira_json.hpp"
#include "jira_list_scan.hpp"
#include "jira_listing.hpp"
#include "jira_login_proof.hpp"
#include "jira_sync_plan.hpp"
#include "jira_time.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

constexpr const char *LISTING_ORDER = "created ASC, key ASC"; // neither an edit nor a move shifts an issue in it
constexpr size_t MOST_IDS = 5000;                             // on a page of ids alone (J-2)
constexpr size_t MOST_FETCHED = 1000;                         // by one bulkfetch, of three simple fields (J-24)
constexpr size_t MOST_RECONCILED = 50;                        // by one search (J-17)

[[noreturn]] void AnotherUser(const Site &site) {
	throw IOException("Jira answered as another user than the one of secret '" + site.Login().secret_name +
	                  "'. Run the statement again, and check that no proxy keeps answers for others");
}

//! Sends the questions of one function, and sees to it that the user who began the run gets every answer. LoginProof
//! compares with the user whom /myself named last, whichever statement asked; and it takes an answer for nobody if
//! /myself works again afterwards, by which issues could be missing.
class Asking {
public:
	Asking(ClientContext &context, const SyncStart &start)
	    : context(context), start(start), site(*start.site), myself(site.Api().Myself().target) {
	}

	Response Ask(const Request &request) {
		auto answer = site.Ask(context, request);
		Look(request, answer);
		return answer;
	}
	//! Before anything of the answer is believed.
	void Look(const Request &request, Response &answer) {
		if (request.target == myself) {
			Compare(site.ReadMyself(answer).account_id);
			open = false;
			return;
		}
		if (answer.status < 200 || answer.status >= 300) {
			return; // whoever reads it throws, or asks for less
		}
		site.CheckAnswer(request, answer);
		const auto user = answer.Header("x-aaccountid");
		if (!user.empty()) {
			Compare(user);
		} else if (start.names_user) {
			site.ProveLogin(context); // says more, if the token was revoked
			throw IOException("Jira's answer to " + request.method + " " +
			                  request.target.substr(0, request.target.find('?')) +
			                  " does not name the user of secret '" + site.Login().secret_name +
			                  "', as if nobody had logged in, so issues could be missing. Run the statement again");
		} else {
			open = true;
		}
	}
	//! After the last answer.
	void Finish() {
		if (open) {
			Ask(site.Api().Myself());
		}
	}

private:
	void Compare(const string &user) const {
		if (user != start.me.account_id) {
			AnotherUser(site);
		}
	}

	ClientContext &context;
	const SyncStart &start;
	Site &site;
	const string myself;
	bool open = false; //!< an answer named nobody since /myself was asked last
};

//! Throws for what is no id: Jira would leave it out like an issue that is gone. Each id once, in their order.
std::vector<std::string> OnlyIds(const vector<string> &ids) {
	IdSet seen;
	std::vector<std::string> once;
	for (auto &id : ids) {
		uint64_t number;
		if (!ParseIssueId(id, number)) {
			throw InvalidInputException("jira_sync: '" + id + "' is not the id of an issue");
		}
		if (seen.Insert(number)) {
			once.push_back(id);
		}
	}
	return once;
}

void Search(ClientContext &context, const SyncStart &start, const ProjectScope &scope, JqlParts query,
            const std::vector<std::string> &only,
            const std::function<void(const std::vector<std::string> &ids)> &page) {
	std::vector<std::string> conditions;
	if (!only.empty()) { // an id that is gone finds nothing and is no error (J-6)
		conditions.push_back("id IN (" + StringUtil::Join(vector<string>(only.begin(), only.end()), ", ") + ")");
	}
	const auto projects = scope.Condition();
	if (!projects.empty()) {
		conditions.push_back(projects);
	}
	query.order_by = LISTING_ORDER;
	SearchRequest first;
	first.jql = BuildJql(query, conditions);
	first.reconcile = only;
	SearchPages pages(start.site, std::move(first), scope, false);
	Asking asking(context, start);
	for (auto step = PageStep::MORE; step == PageStep::MORE;) {
		auto answer = asking.Ask(pages.Next(MOST_IDS));
		ListedPage listed;
		step = pages.Accept(answer, listed);
		if (!listed.ids.empty()) {
			page(listed.ids);
		}
	}
	asking.Finish();
}

FoundIssue ReadFound(yyjson_val *issue, const string &id) {
	const auto fields = JsonMember(issue, "fields");
	const auto project = JsonMember(fields, "project");
	FoundIssue found;
	found.project_id = JsonText(project, "id");
	found.project_key = JsonText(project, "key");
	uint64_t number;
	if (!ParseIssueId(found.project_id, number) || found.project_key.empty()) {
		throw IOException("Jira's issue/bulkfetch: issue " + id + " came without its project");
	}
	const auto archived = JsonMember(fields, "archiveddate");
	found.archived = archived && !yyjson_is_null(archived);
	if (!ParseTimestamp(JsonText(fields, "updated"), found.updated)) {
		found.updated = NO_TIME;
	}
	return found;
}

} // namespace

SyncStart BeginSync(ClientContext &context, const Attached &attached, const string &query, const JqlParts &parts) {
	SyncStart start;
	start.site = PresentSite(context, *attached.site);
	auto &site = *start.site;
	auto answer = site.Ask(context, site.Api().Myself());
	start.me = site.ReadMyself(answer);
	const auto user = answer.Header("x-aaccountid");
	if (!user.empty() && user != start.me.account_id) {
		AnotherUser(site);
	}
	start.names_user = !user.empty();
	if (!ParseHttpDate(answer.Header("date"), start.server_time)) {
		throw IOException("jira_sync: Jira's answer has no readable Date header, and without Jira's clock a run could "
		                  "miss changes. A proxy may have removed it");
	}
	start.metadata = MetadataOf(context, site, attached.options.rich_text, true);
	CheckJql(context, site, "jira_sync", query, parts);
	return start;
}

void ListIssueIds(ClientContext &context, const SyncStart &start, const ProjectScope &scope, const JqlParts &query,
                  const std::function<void(const std::vector<std::string> &ids)> &page) {
	Search(context, start, scope, query, {}, page);
}

std::map<string, FoundIssue> FetchExisting(ClientContext &context, const SyncStart &start, const vector<string> &ids) {
	std::map<string, FoundIssue> found;
	auto asked = OnlyIds(ids);
	if (asked.empty()) {
		return found;
	}
	const auto fetching = make_shared_ptr<Fetching>(start.site, ProjectScope(), Asked::IDS);
	fetching->fields = {"project", "archiveddate", "updated"};
	fetching->rule = {MOST_FETCHED, MOST_FETCHED};
	IssueFetch fetch(fetching, std::move(asked));
	Asking asking(context, start);
	LoginProof proof(start.site); // IssueFetch wants one; `asking` is stricter
	std::set<string> refused;     // named in issueErrors at least once
	while (!fetch.IsDone()) {
		auto answer = asking.Ask(fetch.Next());
		FetchedPage page;
		if (!fetch.Accept(answer, proof, page)) {
			continue; // too much at once
		}
		for (auto issue : page.issues) {
			const auto id = JsonText(issue, "id");
			found[id] = ReadFound(issue, id);
		}
		refused.insert(page.again.begin(), page.again.end());
	}
	for (auto &id : refused) {
		if (!found.count(id)) {
			throw IOException("Jira could not deliver issue " + id +
			                  ", and then left it out without a word. Run the statement again");
		}
	}
	asking.Finish();
	return found;
}

std::set<string> FindReconciled(ClientContext &context, const SyncStart &start, const ProjectScope &scope,
                                const JqlParts &query, const vector<string> &ids) {
	std::set<string> found;
	const auto asked = OnlyIds(ids);
	for (size_t first = 0; first < asked.size(); first += MOST_RECONCILED) {
		const auto end = MinValue(first + MOST_RECONCILED, asked.size());
		const std::vector<std::string> block(asked.begin() + static_cast<std::ptrdiff_t>(first),
		                                     asked.begin() + static_cast<std::ptrdiff_t>(end));
		const std::set<string> wanted(block.begin(), block.end());
		Search(context, start, scope, query, block, [&](const std::vector<std::string> &page) {
			for (auto &id : page) {
				if (wanted.count(id)) {
					found.insert(id);
				}
			}
		});
	}
	return found;
}

std::map<string, SeenProject> ProjectsNow(ClientContext &context, const SyncStart &start) {
	std::map<string, SeenProject> projects;
	Asking asking(context, start);
	const auto &api = start.site->Api();
	ReadList(
	    context, start.site, [&](size_t start_at) { return api.ProjectsToBrowse(start_at); }, "values", "id",
	    [&](yyjson_val *project) {
		    const auto id = IdText(JsonMember(project, "id")), key = JsonText(project, "key");
		    uint64_t number;
		    if (!ParseIssueId(id, number) || key.empty()) {
			    throw IOException("Jira answered GET /rest/api/3/project/search with a project without a key or an id");
		    }
		    projects[id] = {key, yyjson_is_true(JsonMember(project, "archived"))};
	    },
	    [&](const Request &request, Response &answer) { asking.Look(request, answer); });
	asking.Finish();
	return projects;
}

} // namespace jira
} // namespace duckdb
