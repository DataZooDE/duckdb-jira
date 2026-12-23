#include "jira_names.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 2C)";

struct SiteNames::State {};

// Does not throw: a Site makes one before anybody asks for names.
SiteNames::SiteNames() = default;

SiteNames::~SiteNames() = default;

SiteFacts SiteNames::Facts(ClientContext &, Site &, const vector<Pred> &) {
	throw NotImplementedException(NOT_YET);
}

vector<bool> SiteNames::Check(ClientContext &, Site &, const vector<string> &) {
	throw NotImplementedException(NOT_YET);
}

void SiteNames::Clear() {
	throw NotImplementedException(NOT_YET);
}

} // namespace jira
} // namespace duckdb
