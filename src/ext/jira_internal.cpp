// Stubs: package S4 of docs/design/sync.md.
#include "jira_internal.hpp"

#include "duckdb/main/database.hpp"

namespace duckdb {
namespace jira {

string Quote(const string &identifier) {
	return identifier;
}

string Literal(const string &text) {
	return text;
}

Internal::Internal(ClientContext &caller_p) : caller(caller_p), connection(*caller_p.db) {
}

Internal::Rows Internal::Run(const string &) {
	return Rows();
}

Internal::Rows Internal::RunToTheEnd(const string &) {
	return Rows();
}

Value Internal::One(const string &) {
	return Value();
}

bool Internal::TableExists(const string &, const string &, const string &) {
	return false;
}

vector<std::pair<string, string>> Internal::TableColumns(const string &, const string &, const string &) {
	return {};
}

ClientContext &Internal::Context() {
	return *connection.context;
}

} // namespace jira
} // namespace duckdb
