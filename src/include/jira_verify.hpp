// What Jira stored against what was sent. No DuckDB.
#pragma once

#include <string>
#include <vector>

#include "jira_change.hpp"

namespace duckdb {
namespace jira {

struct Comparison {
	Verification verification = Verification::UNVERIFIABLE;
	std::vector<std::string> different; //!< labels of the fields that are not as sent
	std::string detail;                 //!< [{"field", "sent", "stored"}], not redacted, at most 4 KB
	//! Not one of the fields holds what was sent. With an `updated` that did not move: Jira accepted the edit and did
	//! not make it.
	bool none_stored = false;
};

//! `issue_json`: an issue as bulkfetch or returnIssue give it. Rich text is compared as text, labels as a set, a sprint
//! by whether it is among the stored ones. A field that is missing there is unverifiable.
Comparison CompareStored(const std::vector<SentField> &sent, const std::string &issue_json);

} // namespace jira
} // namespace duckdb
