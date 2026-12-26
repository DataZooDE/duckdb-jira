// Reads named issues with issue/bulkfetch: for issues and for every table whose rows come inside of issues.
#pragma once

#include <memory>

#include "datazoo/http/exchange.hpp"
#include "duckdb.hpp"

#include "jira_answers.hpp"
#include "jira_blocks.hpp"
#include "jira_ids.hpp"
#include "jira_login_proof.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

class UnreadScan;

using datazoo::http::Outcome;

bool IsLimited(const ProjectScope &scope);

//! Too large, or without a byte for as long as the time-out: the same question would only take as long again.
bool IsTooMuch(const Outcome &outcome);
//! A block or a page of whole issues that was too heavy comes back at once, to be halved, and is not repeated.
void GiveUpHeavyBlocks(datazoo::http::Policy &policy);

//! What the blocks of one scan ask for, and what they learn about its issues. Any thread.
struct Fetching {
	Fetching(shared_ptr<Site> site, ProjectScope scope, Asked asked);

	const shared_ptr<Site> site;
	const ProjectScope scope;
	const Asked asked;
	vector<string> fields; //!< with project if the scope is limited
	BlockRule rule {100, 100};
	bool transitions = false;      //!< also those that each issue can take now
	shared_ptr<UnreadScan> unread; //!< learns which ids did not come; null: nobody wants to know

	//! How many issues a block asks for at a time, by the weight of those seen so far.
	size_t AtATime();
	void Weigh(size_t more_issues, size_t more_bytes);
	//! So many at a time were too much: the blocks that begin from now on ask for fewer.
	void TooMany(size_t count);
	//! False: another answer brought the issue already. Two keys can lead to one issue.
	bool IsNew(const string &id);

private:
	mutex lock;
	IdSet seen;
	size_t issues = 0, bytes = 0, most = 1000;
};

//! The issues of one block, in as many requests as it takes until each is brought or known to be gone.
class IssueFetch {
public:
	//! At least one id.
	IssueFetch(shared_ptr<Fetching> scan, std::vector<std::string> ids);

	//! Nothing is left to ask for.
	bool IsDone() const;
	Request Next();
	//! The answer to Next(), which `proof` looks at. False: it was too much, and Next() asks for less.
	bool Accept(Response &answer, LoginProof &proof, FetchedPage &page);
	//! False: there is no less to ask for.
	bool Failed(const Outcome &outcome);

private:
	bool Halve();

	const shared_ptr<Fetching> scan;
	std::vector<std::string> ids;    //!< until the first request
	std::unique_ptr<BlockPlan> plan; //!< from then on
	std::vector<std::string> asked;  //!< by the next request, or the one under way
	Request request;                 //!< sent last
};

} // namespace jira
} // namespace duckdb
