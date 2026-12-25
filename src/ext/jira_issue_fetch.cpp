#include "jira_issue_fetch.hpp"

#include "jira_json.hpp"
#include "jira_unread.hpp"
#include "jira_write_api.hpp"

#include <algorithm>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

constexpr std::chrono::seconds READ_TIMEOUT {60}; // the transport's: without a byte

bool IsTooSlow(const http::Attempt &attempt) {
	return attempt.failure == http::Failure::RECEIVE &&
	       attempt.took >= READ_TIMEOUT - std::chrono::seconds(1); // a timer can be early
}

bool IsTooHeavy(const http::Attempt &attempt) {
	return attempt.Answered() ? attempt.response.status == 504 : IsTooSlow(attempt);
}

//! A block, or a page of whole issues, that can be halved: repeated as it is, it would only take as long again. A page
//! of bare ids is light, so it is repeated.
bool CanBeHalved(const Request &request) {
	const bool block = StringUtil::EndsWith(request.target, "/issue/bulkfetch");
	if (!block && !StringUtil::EndsWith(request.target, "/search/jql")) {
		return false;
	}
	const auto doc = ReadJson(request.body);
	const auto root = JsonRoot(doc);
	if (block) {
		return yyjson_arr_size(JsonMember(root, "issueIdsOrKeys")) > 1;
	}
	const auto fields = JsonMember(root, "fields");
	const bool ids = yyjson_arr_size(fields) == 1 && JsonText(yyjson_arr_get_first(fields)) == "id";
	return !ids && yyjson_get_uint(JsonMember(root, "maxResults")) > 1;
}

//! The library asks give_up without the request, but calls observe with it right before, on the same thread.
bool &ToBeHalved() {
	static thread_local bool to_be_halved = false;
	return to_be_halved;
}

string Undelivered(const FetchedPage &page) {
	const auto count = page.again.size();
	return "Jira could not deliver " +
	       (count == 1 ? "issue " + page.again[0] : std::to_string(count) + " issues, among them " + page.again[0]) +
	       ", although asked several times: " + page.why + (page.why.empty() || page.why.back() == '.' ? "" : ".") +
	       " Without it the result would be incomplete. Run the statement again later";
}

} // namespace

bool IsLimited(const ProjectScope &scope) {
	return !scope.ids.empty() || !scope.keys.empty();
}

bool IsTooMuch(const Outcome &outcome) {
	return IsTooSlow(outcome.attempt) || outcome.attempt.failure == http::Failure::TOO_LARGE;
}

void GiveUpHeavyBlocks(http::Policy &policy) {
	const auto observe = policy.observe;
	const auto give_up = policy.give_up;
	policy.observe = [observe](const Request &request, const http::Attempt &attempt) {
		ToBeHalved() = IsTooHeavy(attempt) && CanBeHalved(request);
		if (observe) {
			observe(request, attempt);
		}
	};
	policy.give_up = [give_up](const http::Attempt &attempt, int number) {
		return ToBeHalved() || (give_up && give_up(attempt, number));
	};
}

Fetching::Fetching(shared_ptr<Site> site, ProjectScope scope, Asked asked)
    : site(std::move(site)), scope(std::move(scope)), asked(asked) {
}

size_t Fetching::AtATime() {
	lock_guard<mutex> guard(lock);
	return NextBlock({MinValue(rule.first, most), MinValue(rule.most, most)}, issues, bytes);
}

void Fetching::Weigh(size_t more_issues, size_t more_bytes) {
	lock_guard<mutex> guard(lock);
	issues += more_issues;
	bytes += more_issues > 0 ? more_bytes : 0;
}

void Fetching::TooMany(size_t count) {
	lock_guard<mutex> guard(lock);
	most = MinValue(most, MaxValue<size_t>(1, count / 2));
}

bool Fetching::IsNew(const string &id) {
	uint64_t number;
	if (!ParseIssueId(id, number)) {
		throw InternalException("jira: an issue without a usable id was read");
	}
	lock_guard<mutex> guard(lock);
	return seen.Insert(number);
}

IssueFetch::IssueFetch(shared_ptr<Fetching> scan, std::vector<std::string> ids)
    : scan(std::move(scan)), ids(std::move(ids)) {
}

bool IssueFetch::IsDone() const {
	return plan && asked.empty();
}

Request IssueFetch::Next() {
	if (!plan) { // not earlier: until now the weight of the issues may have become known
		plan.reset(new BlockPlan(std::move(ids), scan->AtATime()));
		asked = plan->Next();
	}
	request = scan->transitions ? CloudWriteApi(scan->site->Login().origin)->TransitionsOf(asked, scan->fields)
	                            : scan->site->Api().Fetch(asked, scan->fields);
	return request;
}

bool IssueFetch::Accept(Response &answer, LoginProof &proof, FetchedPage &page) {
	// 400: a field with a limit that is not known here, as one of an app may have it. Another mistake stays one below.
	const bool too_many = answer.status == 400 && asked.size() > ISSUES_OF_ANY_FIELD;
	if ((answer.status == 504 || too_many) && Halve()) {
		return false;
	}
	scan->site->CheckAnswer(request, answer);
	const auto bytes = answer.body.size();
	std::string error;
	if (!ReadFetchedPage(std::move(answer.body), asked, scan->asked, scan->scope, page, error)) {
		throw IOException(error);
	}
	scan->Weigh(page.issues.size() + page.outside, bytes);
	// always: whoever is not logged in may see an issue without some of its fields
	proof.Look(answer);
	if (!plan->Again(page.again)) {
		throw IOException(Undelivered(page));
	}
	if (scan->unread && !page.unread.empty()) {
		scan->unread->Unread(page.unread);
	}
	if (scan->asked == Asked::KEYS) {
		auto &issues = page.issues;
		issues.erase(std::remove_if(issues.begin(), issues.end(),
		                            [&](yyjson_val *issue) { return !scan->IsNew(JsonText(issue, "id")); }),
		             issues.end());
	}
	asked = plan->Next();
	return true;
}

bool IssueFetch::Failed(const Outcome &outcome) {
	return IsTooMuch(outcome) && Halve();
}

bool IssueFetch::Halve() {
	const auto count = asked.size();
	if (!plan->Halve()) {
		return false;
	}
	scan->TooMany(count);
	asked = plan->Next();
	return true;
}

} // namespace jira
} // namespace duckdb
