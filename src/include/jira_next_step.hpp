// What helps after a COMMIT that stopped. A statement can simply be run again; a transaction of which something was
// applied must not be, or its creates would exist twice. So an error keeps its reason and its advice apart. No DuckDB.
#pragma once

#include <string>

namespace duckdb {
namespace jira {

//! "<fix>, then send only the skipped changes again<when>"
struct NextStep {
	std::string fix;  //!< "Sign in again: CALL jira_login('acme')"; empty: nothing to do before
	std::string when; //!< " later: the login is still good", or empty
};

} // namespace jira
} // namespace duckdb
