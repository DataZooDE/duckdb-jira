// JQL text: quoting values, naming fields, putting conditions around a user's query. No DuckDB types.
#pragma once

#include <string>
#include <vector>

namespace duckdb {
namespace jira {

//! The value as a JQL string literal, always quoted. False if JQL cannot carry it (control characters, noncharacters,
//! invalid UTF-8): such a value must not be sent.
bool QuoteJql(const std::string &value, std::string &out);

//! A field as a clause name: cf[10016] for a custom field, the name itself for a plain word that is not reserved,
//! quoted otherwise. False like QuoteJql.
bool JqlFieldName(const std::string &field, std::string &out);

bool IsReservedJqlWord(const std::string &word);

//! A user's JQL, cut at its top-level ORDER BY.
struct JqlParts {
	std::string where;    //!< empty: no restriction
	std::string order_by; //!< without the words ORDER BY
	std::string error;    //!< not empty: the text cannot be wrapped in parentheses safely
};

JqlParts SplitJql(const std::string &jql);

//! The restriction that matches every issue. Jira refuses a query without one.
extern const char *const MATCH_ALL_JQL;

//! (where) AND c1 AND c2 ORDER BY order_by; bounded with MATCH_ALL_JQL if there is no restriction at all.
//! Conditions are complete JQL terms (as Translate returns them).
std::string BuildJql(const JqlParts &parts, const std::vector<std::string> &conditions);

} // namespace jira
} // namespace duckdb
