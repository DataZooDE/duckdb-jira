#include "jira_listing.hpp"

#include "jira_answers.hpp"
#include "jira_login_proof.hpp"
#include "jira_page_cursor.hpp"

#include <algorithm>
#include <unordered_set>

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

void LoginProof::Settle(Response &myself) {
	const auto me = site->ReadMyself(myself);
	if (!named.empty() && named != me.account_id) {
		throw IOException("Jira answered as another user than the one of secret '" + site->Login().secret_name +
		                  "'. Run the statement again, and check that no proxy keeps answers for others");
	}
	open = false;
}

struct SearchPages::State {
	State(shared_ptr<Site> site_p, SearchRequest first, ProjectScope scope_p, bool prove_each)
	    : site(site_p), search(std::move(first)), scope(std::move(scope_p)), prove_each(prove_each),
	      check_projects(Has(search.fields, "project") && (!scope.ids.empty() || !scope.keys.empty())),
	      proof(std::move(site_p)) {
	}

	const shared_ptr<Site> site;
	SearchRequest search; //!< the next page
	const ProjectScope scope;
	const bool prove_each, check_projects;

	Request request; //!< sent last
	TokenPageCursor cursor;
	LoginProof proof;
	bool asks_myself = false; //!< the request sent last
	bool listed_all = false;
	IdSet seen;
	size_t pages = 0, empty_pages = 0;

	//! The issue as it is now; its filter can have used an older state. False: it left PROJECTS.
	bool IsInside(const std::string &id, duckdb_yyjson::yyjson_val *issue) const {
		if (!check_projects) { // whoever fetches the issues does it
			return true;
		}
		const auto project = JsonText(JsonMember(JsonMember(issue, "fields"), "project"), "id");
		uint64_t number;
		if (!ParseIssueId(project, number)) {
			throw IOException("Jira's search: issue " + id +
			                  " came without its project, so PROJECTS cannot be checked");
		}
		return scope.Allows(project);
	}
};

SearchPages::SearchPages(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, bool prove_each)
    : state(new State(std::move(site), std::move(first), std::move(scope), prove_each)) {
}

SearchPages::~SearchPages() = default;

Request SearchPages::Next(size_t max) {
	auto &s = *state;
	s.asks_myself = s.proof.IsOpen() && (s.listed_all || s.prove_each);
	s.search.max = max;
	s.request = s.asks_myself ? s.site->Api().Myself() : s.site->Api().Search(s.search);
	return s.request;
}

PageStep SearchPages::Accept(Response &answer, ListedPage &page) {
	auto &s = *state;
	page = ListedPage();
	if (s.asks_myself) {
		s.proof.Settle(answer);
		return s.listed_all ? PageStep::DONE : PageStep::MORE;
	}
	s.site->CheckAnswer(s.request, answer);
	s.proof.Look(answer);
	ListedPage all;
	std::string error;
	if (!ReadListedPage(answer.body, all, error)) {
		throw IOException(error);
	}
	s.pages++;
	const auto step = s.cursor.Advance(all.page);
	if (step == TokenPageCursor::State::FAILED) {
		throw IOException(s.cursor.Error());
	}
	const bool more = step == TokenPageCursor::State::MORE;

	size_t fresh = 0;
	for (size_t i = 0; i < all.ids.size(); i++) {
		uint64_t number;
		if (!ParseIssueId(all.ids[i], number)) {
			throw IOException("Jira's search: an issue in the answer has no usable id");
		}
		if (!s.seen.Insert(number)) {
			continue; // listed again
		}
		fresh++;
		if (s.IsInside(all.ids[i], all.issues[i])) {
			page.ids.push_back(all.ids[i]);
			page.issues.push_back(all.issues[i]);
		}
	}
	s.empty_pages = all.ids.empty() ? s.empty_pages + 1 : 0;
	if (more && !all.ids.empty() && fresh == 0) {
		throw IOException("Jira's search runs in a loop: page " + std::to_string(s.pages) +
		                  " has only issues that were listed before");
	}
	if (more && s.empty_pages == MOST_EMPTY_PAGES) {
		throw IOException("Jira's search does not end: " + std::to_string(MOST_EMPTY_PAGES) +
		                  " pages one after another have no issues and say that more follow");
	}
	page.page = all.page;
	page.doc = std::move(all.doc);
	s.search.token = s.cursor.Token();
	s.listed_all = !more;
	return more || s.proof.IsOpen() ? PageStep::MORE : PageStep::DONE;
}

void SearchPages::Failed(const Outcome &outcome) const {
	state->site->NoAnswer(state->request, outcome);
}

bool SearchPages::IsProven() const {
	return !state->proof.IsOpen();
}

bool SearchPages::AskedForIssues() const {
	return !state->asks_myself;
}

size_t SearchPages::Pages() const {
	return state->pages;
}

struct IssueListing::State {
	SearchPages pages;
	const size_t max;
	const BlockRule rule;
	const MakeRange make, make_beside;
	std::vector<std::string> beside;
	const std::unordered_set<std::string> not_from_pages;

	void Cut(std::vector<Listed> &issues, std::vector<std::unique_ptr<PageSource>> &ranges) const {
		// Nothing is known about the weight of the issues on the first page. Later the largest blocks go out, and
		// each asks for as much at a time as the weight seen until then allows.
		const auto size = std::max<size_t>(1, pages.Pages() == 1 ? rule.first : rule.most);
		for (size_t first = 0; first < issues.size(); first += size) {
			const auto end = std::min(first + size, issues.size());
			std::vector<Listed> block(std::make_move_iterator(issues.begin() + static_cast<std::ptrdiff_t>(first)),
			                          std::make_move_iterator(issues.begin() + static_cast<std::ptrdiff_t>(end)));
			ranges.push_back(make(std::move(block)));
		}
	}

	void CutBeside(std::vector<std::unique_ptr<PageSource>> &ranges) {
		for (size_t first = 0; first < beside.size(); first += rule.first) {
			std::vector<Listed> block;
			for (size_t i = first; i < std::min(first + rule.first, beside.size()); i++) {
				block.push_back({beside[i], "", "", ""});
			}
			ranges.push_back(make_beside(std::move(block)));
		}
		beside.clear();
	}
};

IssueListing::IssueListing(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, BlockRule rule,
                           MakeRange make, std::vector<std::string> beside, MakeRange make_beside) {
	const auto max = first.max;
	std::unordered_set<std::string> skip(beside.begin(), beside.end());
	state.reset(new State {{std::move(site), std::move(first), std::move(scope), false},
	                       max,
	                       rule,
	                       std::move(make),
	                       std::move(make_beside),
	                       std::move(beside),
	                       std::move(skip)});
}

IssueListing::~IssueListing() = default;

Request IssueListing::Next() {
	return state->pages.Next(state->max);
}

PageStep IssueListing::Accept(Response &answer, std::vector<std::unique_ptr<PageSource>> &ranges) {
	ListedPage page;
	const auto step = state->pages.Accept(answer, page);
	std::vector<Listed> issues;
	for (size_t i = 0; i < page.ids.size(); i++) {
		if (state->not_from_pages.count(page.ids[i])) {
			continue;
		}
		const auto project = JsonMember(JsonMember(page.issues[i], "fields"), "project");
		issues.push_back(
		    {page.ids[i], JsonText(page.issues[i], "key"), JsonText(project, "id"), JsonText(project, "key")});
	}
	state->Cut(issues, ranges);
	if (step == PageStep::DONE) {
		state->CutBeside(ranges);
	}
	return step;
}

PageStep IssueListing::Failed(const Outcome &outcome) {
	state->pages.Failed(outcome);
}

bool IssueListing::SawEmptyPage() const {
	return !state->pages.IsProven();
}

} // namespace jira
} // namespace duckdb
