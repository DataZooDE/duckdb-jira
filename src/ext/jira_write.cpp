#include "jira_write.hpp"

namespace duckdb {
namespace jira {

JiraTransaction::JiraTransaction(TransactionManager &manager, ClientContext &context) : Transaction(manager, context) {
}

//! Until package 8 of docs/design/writes.md: nothing calls it yet.
string FlushStaged(ClientContext &, JiraTransaction &) {
	throw NotImplementedException("jira: not built yet: package 8");
}

} // namespace jira
} // namespace duckdb
