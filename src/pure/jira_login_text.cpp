// Stubs: package 5A of docs/design/login.md.
#include "jira_login_text.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: the texts of a login are not built yet (package 5A)");
}

} // namespace

LoginKind LoginKindOf(const std::string &) {
	NotBuilt();
}

std::string NoLoginYet(const std::string &) {
	NotBuilt();
}

std::string LoginFailed(const LoginName &, const datazoo::oauth2::LoginError &, bool) {
	NotBuilt();
}

std::string SignedInAgain(const std::string &, const std::string &) {
	NotBuilt();
}

std::string CannotStore(const std::string &, const std::string &) {
	NotBuilt();
}

std::string MissingScopeAdvice(const LoginName &) {
	NotBuilt();
}

std::string RefusedLoginAdvice(const LoginName &) {
	NotBuilt();
}

std::string OnlyReads(const LoginName &) {
	NotBuilt();
}

std::string NoCloudId(const std::string &, const std::string &, const std::string &) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
