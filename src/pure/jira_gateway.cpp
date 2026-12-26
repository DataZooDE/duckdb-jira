// Where the requests of a login go, and what Atlassian answers about it (docs/design/login.md, 4 and 7).
#include "jira_gateway.hpp"

#include <algorithm>
#include <stdexcept>

#include "jira_json.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

using datazoo::http::Origin;
using datazoo::http::ParseUrl;
using datazoo::http::Request;

const char *const TENANT_INFO = "/_edge/tenant_info";

std::string Lower(std::string s) {
	for (auto &c : s) {
		c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	}
	return s;
}

int Hex(char c) {
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

//! Percent-decoded until nothing changes: a proxy and a server can each decode once.
std::string Decoded(std::string text) {
	for (bool changed = true; changed;) {
		changed = false;
		std::string out;
		for (size_t i = 0; i < text.size(); i++) {
			if (text[i] == '%' && i + 2 < text.size() && Hex(text[i + 1]) >= 0 && Hex(text[i + 2]) >= 0) {
				out += static_cast<char>(Hex(text[i + 1]) * 16 + Hex(text[i + 2]));
				i += 2;
				changed = true;
			} else {
				out += text[i];
			}
		}
		text = std::move(out);
	}
	return text;
}

//! A "." or ".." segment, however it is written: also with '\' between, or with a parameter that a server cuts off.
bool HasDotSegment(const std::string &path) {
	const auto text = Decoded(path);
	size_t start = 0;
	while (start <= text.size()) {
		const auto end = std::min(text.find_first_of("/\\", start), text.size());
		auto segment = text.substr(start, end - start);
		segment = segment.substr(0, segment.find_first_of(";#?"));
		if (segment == "." || segment == "..") {
			return true;
		}
		start = end + 1;
	}
	return false;
}

bool Below(const std::string &path, const std::string &prefix) {
	return path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0 && path[prefix.size()] == '/';
}

bool IsUuid(const std::string &text) {
	if (text.size() != 36) {
		return false;
	}
	for (size_t i = 0; i < text.size(); i++) {
		const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
		if (dash ? text[i] != '-' : Hex(text[i]) < 0) {
			return false;
		}
	}
	return true;
}

Request Reading(const Origin &origin, const std::string &target) {
	auto request = Request::Make("GET", {origin, target});
	request.headers = {{"Accept", "application/json"}};
	return request;
}

//! A page of a proxy or a login: by its label or by how it begins.
bool IsPage(const datazoo::http::Response &answer) {
	const auto start = answer.body.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
	return Lower(answer.Header("content-type")).find("text/html") != std::string::npos ||
	       (start != std::string::npos && answer.body[start] == '<');
}

} // namespace

std::string SiteBase::Text() const {
	return origin.Base() + prefix;
}

bool SiteBase::Covers(const Request &request) const {
	const auto path = request.target.substr(0, request.target.find('?'));
	return request.origin == origin && Below(path, prefix) && !HasDotSegment(path);
}

std::string SiteBase::Shown(const std::string &target) const {
	const auto path = target.substr(0, target.find('?'));
	return Below(path, prefix) ? path.substr(prefix.size()) : path;
}

AtlassianHosts HostsOf(const Origin &site) {
	if (site.host == "127.0.0.1" || site.host == "localhost" || site.host == "[::1]") {
		return {site, site};
	}
	return {ParseUrl("https://auth.atlassian.com").origin, ParseUrl("https://api.atlassian.com").origin};
}

SiteBase GatewayOf(const AtlassianHosts &hosts, const std::string &cloud_id) {
	if (!IsUuid(cloud_id)) {
		throw std::invalid_argument("jira: the cloud id is not a UUID");
	}
	return SiteBase(hosts.api, "/ex/jira/" + cloud_id);
}

datazoo::oauth2::Provider AtlassianProvider(const AtlassianHosts &hosts) {
	datazoo::oauth2::Provider provider;
	provider.name = "Atlassian";
	provider.authorization_url = hosts.login.Base() + "/authorize";
	provider.token_url = hosts.login.Base() + "/oauth/token";
	provider.format = datazoo::oauth2::TokenRequestFormat::JSON;
	provider.pkce = false; // not in Atlassian's documentation (login.md, 8)
	provider.authorization_params = {{"audience", "api.atlassian.com"}, {"prompt", "consent"}};
	// a used refresh token works for 10 minutes more, so a refresh is repeated like a read (login.md, 5)
	provider.refresh_tokens_rotate = false;
	provider.default_lifetime = 3600;
	return provider;
}

Request GrantedSitesRequest(const AtlassianHosts &hosts) {
	return Reading(hosts.api, "/oauth/token/accessible-resources");
}

std::vector<GrantedSite> ParseGrantedSites(const std::string &body) {
	const auto fail = [] {
		throw std::invalid_argument("jira: this is not a list of accessible resources");
	};
	const auto doc = ReadJson(body);
	const auto root = JsonRoot(doc);
	if (!yyjson_is_arr(root)) {
		fail();
	}
	std::vector<GrantedSite> sites;
	size_t i, n;
	yyjson_val *entry;
	yyjson_arr_foreach(root, i, n, entry) {
		GrantedSite site;
		site.cloud_id = JsonText(entry, "id");
		site.url = JsonText(entry, "url");
		site.name = JsonText(entry, "name");
		const auto scopes = JsonMember(entry, "scopes");
		if (site.cloud_id.empty() || site.url.empty() || (scopes && !yyjson_is_arr(scopes))) {
			fail();
		}
		size_t j, m;
		yyjson_val *scope;
		yyjson_arr_foreach(scopes, j, m, scope) {
			if (!yyjson_is_str(scope)) {
				fail();
			}
			site.scopes.push_back(JsonText(scope));
		}
		sites.push_back(std::move(site));
	}
	return sites;
}

const GrantedSite *FindSite(const std::vector<GrantedSite> &sites, const Origin &site) {
	for (auto &entry : sites) {
		try {
			if (ParseUrl(entry.url).origin == site) {
				return &entry;
			}
		} catch (std::invalid_argument &) {
			// an entry that is no address is not this site
		}
	}
	return nullptr;
}

Request TenantInfoRequest(const Origin &site) {
	return Reading(site, TENANT_INFO);
}

std::string ParseTenantInfo(const std::string &body) {
	const auto doc = ReadJson(body);
	const auto id = JsonText(JsonRoot(doc), "cloudId");
	if (!IsUuid(id)) {
		throw std::invalid_argument("jira: there is no cloud id in the answer of tenant_info");
	}
	return id;
}

Unauthorized KindOf401(const datazoo::http::Response &answer) {
	if (answer.status != 401) {
		return Unauthorized::NONE;
	}
	// JSON by its label too, as the flush of a COMMIT asks (writes.md, P-8)
	if (Lower(answer.Header("content-type")).find("json") == std::string::npos) {
		return Unauthorized::UNCLEAR;
	}
	const auto doc = ReadJson(answer.body);
	const auto root = JsonRoot(doc);
	std::vector<std::string> said;
	const auto messages = JsonMember(root, "errorMessages"); // Jira's own form
	const auto code = JsonMember(root, "code");              // the gateway's
	const bool jira = yyjson_is_arr(messages);
	const bool gateway =
	    yyjson_is_int(code) && yyjson_get_int(code) == 401 && yyjson_is_str(JsonMember(root, "message"));
	if (!jira && !gateway) {
		return Unauthorized::UNCLEAR;
	}
	if (jira) {
		size_t i, n;
		yyjson_val *message;
		yyjson_arr_foreach(messages, i, n, message) {
			said.push_back(JsonText(message));
		}
	}
	said.push_back(JsonText(root, "message"));
	const bool scope = std::any_of(said.begin(), said.end(), [](const std::string &text) {
		return Lower(text).find("scope does not match") != std::string::npos;
	});
	return scope ? Unauthorized::SCOPE : Unauthorized::TOKEN;
}

bool ReadWantsNewToken(const datazoo::http::Response &answer) {
	const auto kind = KindOf401(answer);
	return kind == Unauthorized::TOKEN || (kind == Unauthorized::UNCLEAR && !IsPage(answer));
}

bool MayWrite(const std::string &granted_scope) {
	bool known = false;
	for (size_t start = 0; start < granted_scope.size();) {
		const auto end = std::min(granted_scope.find(' ', start), granted_scope.size());
		if (end > start) {
			known = true;
			if (granted_scope.compare(start, 6, "write:") == 0) {
				return true;
			}
		}
		start = end + 1;
	}
	return !known;
}

} // namespace jira
} // namespace duckdb
