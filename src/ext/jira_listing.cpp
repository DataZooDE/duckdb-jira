#include "jira_listing.hpp"

#include "jira_answers.hpp"
#include "jira_login_proof.hpp"
#include "jira_page_cursor.hpp"
#include "jira_surrogates.hpp"

#include <algorithm>

namespace duckdb {
namespace jira {

namespace {

//! Pages without issues but with a new token could go on for ever.
constexpr size_t MOST_EMPTY_PAGES = 100;

bool Has(const std::vector<std::string> &fields, const char *name) {
	return std::find(fields.begin(), fields.end(), name) != fields.end();
}

} // namespace

LoginProof::LoginProof(shared_ptr<Site> site_p) : site(std::move(site_p)) {
}

void LoginProof::Look(const Response &answer) {
	if (site->Proven(answer)) {
		return;
	}
	open = true;
	const auto user = answer.Header("x-aaccountid");
	named = user.empty() ? named : user;
}

void LoginProof::Settle(const Response &myself) {
	const auto me = site->ReadMyself(myself);
	if (!named.empty() && named != me.account_id) {
		throw IOException("Jira answered as another user than the one of secret '" + site->Login().secret_name +
		                  "'. Run the statement again, and check that no proxy keeps answers for others");
	}
	open = false;
}

struct IssueListing::State {
	State(shared_ptr<Site> site_p, SearchRequest first, ProjectScope scope_p, BlockRule rule_p, MakeRange make_p)
	    : site(site_p), search(std::move(first)), scope(std::move(scope_p)), rule(rule_p), make(std::move(make_p)),
	      proof(std::move(site_p)), with_project(Has(search.fields, "project")),
	      limited(!scope.ids.empty() || !scope.keys.empty()) {
	}

	const shared_ptr<Site> site;
	SearchRequest search; //!< the next page
	const ProjectScope scope;
	const BlockRule rule;
	const MakeRange make;

	Request request; //!< sent last
	TokenPageCursor cursor;
	LoginProof proof;
	const bool with_project, limited;
	bool listed_all = false; //!< only the proof is left
	IdSet seen;
	size_t pages = 0, empty_pages = 0;

	//! The issue as it is now; its filter can have used an older state. False: it left PROJECTS.
	bool Read(const std::string &id, duckdb_yyjson::yyjson_val *issue, Listed &out) const {
		const auto project = JsonMember(JsonMember(issue, "fields"), "project");
		out = {id, JsonText(issue, "key"), JsonText(project, "id"), JsonText(project, "key")};
		if (!with_project || !limited) { // whoever fetches the issues checks it
			return true;
		}
		uint64_t number;
		if (!ParseIssueId(out.project_id, number)) {
			throw IOException("Jira's search: issue " + id +
			                  " came without its project, so PROJECTS cannot be checked");
		}
		return scope.Allows(out.project_id);
	}

	void Cut(std::vector<Listed> &issues, std::vector<std::unique_ptr<PageSource>> &ranges) const {
		// Nothing is known about the weight of the issues on the first page. Later the largest blocks go out, and
		// each asks for as much at a time as the weight seen until then allows.
		const auto size = std::max<size_t>(1, pages == 1 ? rule.first : rule.most);
		for (size_t first = 0; first < issues.size(); first += size) {
			const auto end = std::min(first + size, issues.size());
			std::vector<Listed> block(std::make_move_iterator(issues.begin() + static_cast<std::ptrdiff_t>(first)),
			                          std::make_move_iterator(issues.begin() + static_cast<std::ptrdiff_t>(end)));
			ranges.push_back(make(std::move(block)));
		}
	}
};

IssueListing::IssueListing(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, BlockRule rule,
                           MakeRange make)
    : state(new State(std::move(site), std::move(first), std::move(scope), rule, std::move(make))) {
}

IssueListing::~IssueListing() = default;

Request IssueListing::Next() {
	auto &api = state->site->Api();
	state->request = state->listed_all ? api.Myself() : api.Search(state->search);
	return state->request;
}

PageStep IssueListing::Accept(Response &answer, std::vector<std::unique_ptr<PageSource>> &ranges) {
	auto &s = *state;
	if (s.listed_all) {
		s.proof.Settle(answer);
		return PageStep::DONE;
	}
	s.site->CheckAnswer(s.request, answer);
	s.proof.Look(answer);
	ReplaceHalfSurrogates(answer.body);
	ListedPage page;
	std::string error;
	if (!ReadListedPage(answer.body, page, error)) {
		throw IOException(error);
	}
	s.pages++;
	const auto step = s.cursor.Advance(page.page);
	if (step == TokenPageCursor::State::FAILED) {
		throw IOException(s.cursor.Error());
	}
	const bool more = step == TokenPageCursor::State::MORE;

	std::vector<Listed> issues;
	size_t fresh = 0;
	for (size_t i = 0; i < page.ids.size(); i++) {
		uint64_t number;
		if (!ParseIssueId(page.ids[i], number)) {
			throw IOException("Jira's search: an issue in the answer has no usable id");
		}
		if (!s.seen.Insert(number)) {
			continue; // listed again
		}
		fresh++;
		Listed issue;
		if (s.Read(page.ids[i], page.issues[i], issue)) {
			issues.push_back(std::move(issue));
		}
	}
	s.empty_pages = page.ids.empty() ? s.empty_pages + 1 : 0;
	if (more && !page.ids.empty() && fresh == 0) {
		throw IOException("Jira's search runs in a loop: page " + std::to_string(s.pages) +
		                  " has only issues that were listed before");
	}
	if (more && s.empty_pages == MOST_EMPTY_PAGES) {
		throw IOException("Jira's search does not end: " + std::to_string(MOST_EMPTY_PAGES) +
		                  " pages one after another have no issues and say that more follow");
	}
	s.Cut(issues, ranges);
	s.search.token = s.cursor.Token();
	s.listed_all = !more;
	return more || s.proof.IsOpen() ? PageStep::MORE : PageStep::DONE;
}

PageStep IssueListing::Failed(const Outcome &outcome) {
	state->site->NoAnswer(state->request, outcome);
}

bool IssueListing::SawEmptyPage() const {
	return state->proof.IsOpen();
}

} // namespace jira
} // namespace duckdb
