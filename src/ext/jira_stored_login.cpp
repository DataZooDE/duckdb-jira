// Stub: package 5W of docs/design/login.md.
#include "jira_stored_login.hpp"

namespace duckdb {
namespace jira {

std::shared_ptr<StoredLogin> StoredLogin::Of(ClientContext &, const string &) {
	throw NotImplementedException("jira: a stored login is not built yet (package 5W)");
}

} // namespace jira
} // namespace duckdb
