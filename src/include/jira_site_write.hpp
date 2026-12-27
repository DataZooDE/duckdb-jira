// The requests of a COMMIT, with the login that the statements were staged with.
//
// DuckDB has taken the transaction away before it commits, so no secret can be read then: Site::Send cannot be used.
// What can fail before the first request (external access, the CA file) is done once, by the constructor.
#pragma once

#include <memory>

#include "datazoo/http/redactor.hpp"
#include "duckdb.hpp"

#include "jira_flush.hpp"
#include "jira_retry.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! What Site::ForCommit has read.
struct CommitParts {
	std::shared_ptr<datazoo::http::Transport> reads, writes; //!< writes wait 180 s for an answer
	datazoo::http::ConnectionPool &pool;
	std::shared_ptr<SiteTraffic> traffic;
	std::shared_ptr<datazoo::http::Authenticator> login;
	std::shared_ptr<datazoo::http::Redactor> redactor; //!< SiteLogin::Texts
	std::shared_ptr<datazoo::http::Redactor> bodies;   //!< SiteLogin::Bodies
	RetryLimits limits;
	std::string account_id; //!< as /myself said while staging; empty if it was not asked
};
//! Why a request to a site that asked for a pause is not worth its wait; empty if it is.
std::string PauseMistake(const SiteTraffic &traffic, const RetryLimits &limits);

//! Used by one thread, while the COMMIT runs.
class SiteWriter {
public:
	//! Throws if nothing can be sent: then the flush was NotStarted. `site`: as it was while staging; its secret is not
	//! read again, so a COMMIT goes on after DROP SECRET (ROLLBACK is the way to stop).
	SiteWriter(ClientContext &context, shared_ptr<Site> site);
	~SiteWriter();

	//! A read: repeated like the reads of a scan. Never throws, like Write. The answer to Api().Myself() proves the
	//! login by its text too, as a proxy can cut the header; if nobody asked before, it says who we are.
	Reply Read(const Request &request, const datazoo::http::Canceller &canceller);
	//! As Read, but the body of a 200 comes back as Jira sent it, byte for byte: it is a file, to be compared. It can
	//! hold anything, so it must not be shown.
	Reply Download(const Request &request, const datazoo::http::Canceller &canceller);
	//! A change, with a time-out of 180 s, however it is marked: sent again by the library only after a 429 and if it
	//! surely was not sent. With `look_again` not even then, and it does not wait for a pause of the site either: that
	//! is NOT_SENT with retry_after. Once it is out, its answer is waited for, also after a cancel.
	//! What fails before the request goes out is NOT_SENT, all else LOST. The access token is fetched before that.
	//! After a 401 that says that the change did not run, a login that can fetches a new one and sends once more; with
	//! `look_again` that is NOT_SENT and `uncounted` instead. If it gets none, `stop` says why.
	//! `answer`: also the status and headers of an answer, for a caller that shows them.
	Reply Write(const Request &request, const datazoo::http::Canceller &canceller, bool look_again,
	            Response *answer = nullptr);

	//! Whose login it is; empty if nobody asked while staging.
	const std::string &AccountId() const;

private:
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
