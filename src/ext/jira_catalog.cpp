#include "jira_catalog.hpp"
#include "jira_register.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 1D)";

Attached AttachedAs(ClientContext &, const string &) {
	throw NotImplementedException(NOT_YET);
}

string SuggestAttach(const Attached &, const string &, Access) {
	throw NotImplementedException(NOT_YET);
}

void RegisterCatalog(ExtensionLoader &) {
}

} // namespace jira
} // namespace duckdb
