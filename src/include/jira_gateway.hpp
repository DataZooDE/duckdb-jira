// Where the requests of a login go, and what Atlassian answers about it (docs/design/login.md, 4 and 7). No DuckDB, no
// sockets.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "datazoo/http/request.hpp"
#include "datazoo/oauth2/provider.hpp"

namespace duckdb {
namespace jira {

//! What stands before every path of the REST API: the site itself, or the gateway with the cloud id of the site.
struct SiteBase {
	SiteBase() = default;
	//! Not explicit: the site itself is the usual case.
	SiteBase(datazoo::http::Origin origin_p, std::string prefix_p = std::string()) // NOLINT
	    : origin(std::move(origin_p)), prefix(std::move(prefix_p)) {
	}
	datazoo::http::Origin origin;
	std::string prefix; //!< empty, or "/ex/jira/<cloud id>" without a slash at its end

	//! "https://api.atlassian.com/ex/jira/<cloud id>": pauses and permits belong to this.
	std::string Text() const;
	//! Same origin, and its path is below the prefix: "/ex/jira/<cloud id>/...", never "/ex/jira/<cloud id>0/...",
	//! never with a "." or ".." segment, in any encoding.
	bool Covers(const datazoo::http::Request &request) const;
	//! The path without prefix and parameters, as every text of ours shows it.
	std::string Shown(const std::string &target) const;
};

//! Atlassian's own addresses. For a site on this computer both are that site: the mock and the contract proxy.
struct AtlassianHosts {
	datazoo::http::Origin login; //!< https://auth.atlassian.com
	datazoo::http::Origin api;   //!< https://api.atlassian.com
};
AtlassianHosts HostsOf(const datazoo::http::Origin &site);
//! Throws std::invalid_argument if the cloud id is not a UUID: it enters a path.
SiteBase GatewayOf(const AtlassianHosts &hosts, const std::string &cloud_id);
//! /authorize, /oauth/token, the format of its requests, and which facts of Atlassian's logins the library must know.
datazoo::oauth2::Provider AtlassianProvider(const AtlassianHosts &hosts);

//! An entry of /oauth/token/accessible-resources. A grant belongs to the account and the app, so sites of an earlier
//! consent are listed too, each with its own scopes.
struct GrantedSite {
	std::string cloud_id, url, name;
	std::vector<std::string> scopes;
};
datazoo::http::Request GrantedSitesRequest(const AtlassianHosts &hosts);
//! Throws std::invalid_argument if this is not such a list.
std::vector<GrantedSite> ParseGrantedSites(const std::string &body);
//! The entry whose url is this site, by origin; null: none.
const GrantedSite *FindSite(const std::vector<GrantedSite> &sites, const datazoo::http::Origin &site);

//! GET <site>/_edge/tenant_info, without a login.
datazoo::http::Request TenantInfoRequest(const datazoo::http::Origin &site);
//! Throws std::invalid_argument if there is no UUID in it.
std::string ParseTenantInfo(const std::string &body);

enum class Unauthorized {
	NONE,   //!< not a 401
	TOKEN,  //!< JSON in Jira's or the gateway's own form: a new token may help, and the request did not run
	SCOPE,  //!< the same, and it says that a scope is missing: no new token helps
	UNCLEAR //!< any other 401, such as a page of a proxy: nobody knows who spoke
};
Unauthorized KindOf401(const datazoo::http::Response &answer);
//! For Policy::renew of reads: TOKEN, and UNCLEAR unless it is a page. Jira's own 401 can be plain text.
bool ReadWantsNewToken(const datazoo::http::Response &answer);

//! Scopes, separated by spaces. False only if the list is known and none of them begins with "write:".
bool MayWrite(const std::string &granted_scope);

} // namespace jira
} // namespace duckdb
