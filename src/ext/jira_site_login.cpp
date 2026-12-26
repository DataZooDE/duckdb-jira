// Stubs: packages 5L-a and 5L-b of docs/design/login.md.
#include "jira_site_login.hpp"

namespace duckdb {
namespace jira {

std::shared_ptr<LoginHttp> LoginHttp::Open(ClientContext &, const Credentials &) {
	throw NotImplementedException("jira: requests about a login are not built yet (package 5L-a)");
}

std::shared_ptr<SiteLogin> SiteLogin::Of(ClientContext &, const Credentials &) {
	throw NotImplementedException("jira: the login of a site is not built yet (package 5L-a)");
}

} // namespace jira
} // namespace duckdb
