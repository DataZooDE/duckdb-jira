// Stubs: package 5A of docs/design/login.md.
#include "jira_gateway.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: the gateway is not built yet (package 5A)");
}

} // namespace

std::string SiteBase::Text() const {
	NotBuilt();
}

bool SiteBase::Covers(const datazoo::http::Request &) const {
	NotBuilt();
}

std::string SiteBase::Shown(const std::string &) const {
	NotBuilt();
}

AtlassianHosts HostsOf(const datazoo::http::Origin &) {
	NotBuilt();
}

SiteBase GatewayOf(const AtlassianHosts &, const std::string &) {
	NotBuilt();
}

datazoo::oauth2::Provider AtlassianProvider(const AtlassianHosts &) {
	NotBuilt();
}

datazoo::http::Request GrantedSitesRequest(const AtlassianHosts &) {
	NotBuilt();
}

std::vector<GrantedSite> ParseGrantedSites(const std::string &) {
	NotBuilt();
}

const GrantedSite *FindSite(const std::vector<GrantedSite> &, const datazoo::http::Origin &) {
	NotBuilt();
}

datazoo::http::Request TenantInfoRequest(const datazoo::http::Origin &) {
	NotBuilt();
}

std::string ParseTenantInfo(const std::string &) {
	NotBuilt();
}

Unauthorized KindOf401(const datazoo::http::Response &) {
	NotBuilt();
}

bool ReadWantsNewToken(const datazoo::http::Response &) {
	NotBuilt();
}

bool MayWrite(const std::string &) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
