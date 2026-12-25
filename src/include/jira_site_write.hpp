// The requests of a COMMIT, with the login that the statements were staged with.
//
// DuckDB has taken the transaction away before it commits, so no secret can be read then: Site::Send cannot be used.
// What can fail before the first request (external access, the CA file) is done once, by the constructor.
#pragma once

#include <memory>

#include "duckdb.hpp"

#include "jira_flush.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! Used by one thread, while the COMMIT runs.
class SiteWriter {
public:
	//! Throws if nothing can be sent: then the flush was NotStarted. `site`: as it was while staging; its secret is not
	//! read again, so a COMMIT goes on after DROP SECRET (ROLLBACK is the way to stop).
	SiteWriter(ClientContext &context, shared_ptr<Site> site);
	~SiteWriter();

	//! A read: repeated like the reads of a scan.
	Reply Read(const Request &request, const datazoo::http::Canceller &canceller);
	//! A change, with a time-out of 180 s. Sent again by the library only after a 429 and if it surely was not sent;
	//! with `look_again` not even then. Never throws: what fails before the request goes out is NOT_SENT, all else
	//! LOST.
	Reply Write(const Request &request, const datazoo::http::Canceller &canceller, bool look_again);

private:
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
