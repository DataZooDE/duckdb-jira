// The field issuelinks of one issue: one entry per link and end (J-53). Whatever could mean that a row is missing, there
// twice or says something else than Jira is an error. Values that only do not fit are left to who decodes them.
#pragma once

#include <string>
#include <vector>

#include "jira_json.hpp"

namespace duckdb {
namespace jira {

//! Seen from the issue that shows the link; UNKNOWN: an entry that names no other end.
enum class LinkDirection { UNKNOWN, OUTWARD, INWARD };

struct IssueLink {
	std::string id;
	LinkDirection direction = LinkDirection::UNKNOWN;
	std::string linked_id, linked_key;              //!< of the other end; empty if UNKNOWN
	duckdb_yyjson::yyjson_val *type = nullptr;      //!< as it came
	duckdb_yyjson::yyjson_val *relation = nullptr; //!< type.outward or type.inward, by the direction
};

//! field: the member issuelinks of an issue; null or no member: no links. Appends to out in Jira's order. False with an
//! error text, and out is left as it was.
bool ReadIssueLinks(duckdb_yyjson::yyjson_val *field, const std::string &issue_id, std::vector<IssueLink> &out,
                    std::string &error);

} // namespace jira
} // namespace duckdb
