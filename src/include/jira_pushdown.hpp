// DuckDB's bound expressions as the filters of jira_filter.hpp.
#pragma once

#include "duckdb.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "jira_filter.hpp"
#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

//! A bound filter as Pred: struct members, IN, BETWEEN, list_contains, integer casts on ids; both DuckDB lines. OTHER
//! for the rest.
Pred ToPred(const Expression &filter, const LogicalGet &get, const Metadata &metadata);
//! Error 9, before DuckDB's optimizer: NULL tests on list columns in filters that stand on the scan itself.
void CheckListNulls(LogicalOperator &plan);

} // namespace jira
} // namespace duckdb
