// Jira's strict parser has its say on a user's JQL before it is used.
#pragma once

#include "jira_jql.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! Throws if Jira cannot read `jql` or if it cannot be put in parentheses; `function` begins the text. `parts` is
//! SplitJql(jql). No request without a condition and an order.
void CheckJql(ClientContext &context, Site &site, const string &function, const string &jql, const JqlParts &parts);

} // namespace jira
} // namespace duckdb
