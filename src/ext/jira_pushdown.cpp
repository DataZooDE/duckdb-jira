#include "jira_pushdown.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 2B)";

Pred ToPred(const Expression &, const LogicalGet &, const Metadata &) {
	throw NotImplementedException(NOT_YET);
}

void CheckListNulls(LogicalOperator &) {
	throw NotImplementedException(NOT_YET);
}

} // namespace jira
} // namespace duckdb
