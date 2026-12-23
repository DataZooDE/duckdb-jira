// Whether the answers of a scan came to the user who is logged in. Jira answers a login that stopped working with fewer
// issues, or none, instead of an error.
#pragma once

#include <string>

#include "duckdb.hpp"

#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! Of one listing or one block. Its answers name the user as a rule; if one of them does not, the last request is
//! Api().Myself(), so that no rows are reported as complete before the login is proven.
class LoginProof {
public:
	explicit LoginProof(shared_ptr<Site> site);

	//! An answer in which issues could be missing.
	void Look(const Response &answer);
	//! Myself has to be asked, after the last answer.
	bool IsOpen() const {
		return open;
	}
	//! The answer to it. Throws if it is refused, or if an answer named somebody else.
	void Settle(const Response &myself);

private:
	shared_ptr<Site> site;
	bool open = false;
	std::string named; //!< whom the last unproven answer named; empty: nobody
};

} // namespace jira
} // namespace duckdb
