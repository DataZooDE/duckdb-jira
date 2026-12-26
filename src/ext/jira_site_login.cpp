// The login of a Site: whose it is, where its requests go, and the header they get. The OAuth providers come with
// package 5L-b of docs/design/login.md.
#include "jira_site_login.hpp"

#include "jira_login_text.hpp"
#include "jira_site_write.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "datazoo/oauth2/provider.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <map>
#include <mutex>

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

constexpr std::chrono::seconds TOKEN_TIMEOUT {30}; // for one request to the token endpoint
constexpr const char *GATEWAY = "/ex/jira/";

//! A login that stays as it is: an API token.
class FixedLogin : public http::Authenticator {
public:
	FixedLogin(Origin origin_p, string value_p, string identity_p)
	    : origin(std::move(origin_p)), value(std::move(value_p)), identity(std::move(identity_p)) {
	}
	const Origin &For() const override {
		return origin;
	}
	std::string Authorization(const std::string &, const http::Canceller &) override {
		return value; // there is no better one
	}
	std::string Identity() const override {
		return identity;
	}

private:
	const Origin origin;
	const string value, identity;
};

class AtlassianHttp : public LoginHttp {
public:
	AtlassianHttp(ClientContext &context, const Credentials &login)
	    : site(login.origin), hosts(HostsOf(site)), wire(SiteWire::Open(context, site)), logger(context.logger),
	      redactor(std::make_shared<http::Redactor>()), identity(TokenIdentityOf(login)),
	      token_traffic(SiteWire::TrafficOf(hosts.login.Base() + "/oauth/token " + login.client_id)) {
		redactor->Add(login.client_secret);
		redactor->Add(login.token);
	}

	const AtlassianHosts &Hosts() const override {
		return hosts;
	}

	datazoo::oauth2::TokenAccess Token() override {
		datazoo::oauth2::TokenAccess access {
		    {*wire.transport, wire.pool, token_traffic->governor, http::Clock::System()}};
		access.redactor = redactor.get();
		access.timeout = TOKEN_TIMEOUT;
		access.policy = PolicyFor(token_traffic);
		access.identity = identity;
		return access;
	}

	Response Get(const Request &request_p, const string &bearer, const http::Canceller &canceller) override {
		auto request = request_p;
		const bool known = request.origin == hosts.api ||
		                   (bearer.empty() && (request.origin == site || request.origin == hosts.login));
		if (!known || !SiteBase(request.origin).Covers(request)) {
			throw InvalidInputException(OTHER_ADDRESS);
		}
		const auto base = BaseOf(request);
		const auto traffic = SiteWire::TrafficOf(base.Text());
		const auto mistake = PauseMistake(*traffic, wire.limits);
		if (!mistake.empty()) {
			throw IOException(mistake);
		}
		request.brief = true;
		redactor->Add(bearer);
		// its identity: a connection that is kept belongs to one token
		FixedLogin login(request.origin, "Bearer " + bearer,
		                 datazoo::oauth2::LoginIdentity({"bearer", base.Text(), "", "", bearer, ""}));
		http::Outcome outcome;
		try {
			outcome = http::Exchange({*wire.transport, wire.pool, traffic->governor, http::Clock::System()}, request,
			                         canceller, PolicyFor(traffic), bearer.empty() ? nullptr : &login)
			              .Run();
		} catch (std::invalid_argument &e) {
			throw InvalidInputException(string(e.what()));
		}
		auto &attempt = outcome.attempt;
		if (attempt.Answered()) {
			return std::move(attempt.response);
		}
		if (attempt.failure == http::Failure::CANCELLED) {
			throw InterruptException();
		}
		auto why = "no answer to " + request.method + " " + base.Shown(request.target) +
		           (outcome.attempts > 1 ? " after " + std::to_string(outcome.attempts) + " attempts" : string()) +
		           ": " + attempt.error;
		if (attempt.failure == http::Failure::TLS) {
			why += ". If the site or a proxy uses a certificate authority of your own, name its file in "
			       "jira_ca_cert_file";
		}
		throw IOException(redactor->Redact(why));
	}

	std::shared_ptr<http::Redactor> Redactor() const override {
		return redactor;
	}

private:
	//! Whose pauses and permits count: behind the gateway those of the site.
	SiteBase BaseOf(const Request &request) const {
		const string gateway = GATEWAY;
		if (request.origin != hosts.api || request.target.compare(0, gateway.size(), gateway) != 0) {
			return SiteBase(request.origin);
		}
		const auto end = request.target.find('/', gateway.size());
		return end == string::npos ? SiteBase(request.origin) : SiteBase(request.origin, request.target.substr(0, end));
	}

	http::Policy PolicyFor(const std::shared_ptr<SiteTraffic> &traffic) const {
		auto policy = RetryPolicy(wire.limits, traffic, http::Clock::System());
		const auto remember = policy.observe;
		const auto log = logger;
		const auto clean = redactor;
		policy.observe = [remember, log, clean](const Request &sent, const http::Attempt &attempt) {
			http::LogAttempt(*log, clean.get(), sent, attempt);
			remember(sent, attempt);
		};
		return policy;
	}

	const Origin site;
	const AtlassianHosts hosts;
	const SiteWire wire;
	const shared_ptr<Logger> logger;
	const std::shared_ptr<http::Redactor> redactor;
	const string identity;
	const std::shared_ptr<SiteTraffic> token_traffic;
};

//! The cloud ids that the sites named, for the life of the DuckDB instance.
class CloudIds : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "jira_cloud_ids";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(); // never evicted
	}

	//! Two statements that begin at once may both ask.
	static string Of(ClientContext &context, const Credentials &login) {
		const auto ids = ObjectCache::GetObjectCache(context).GetOrCreate<CloudIds>(ObjectType());
		const auto site = login.origin.Base();
		{
			std::lock_guard<std::mutex> guard(ids->lock);
			const auto known = ids->by_site.find(site);
			if (known != ids->by_site.end()) {
				return known->second;
			}
		}
		const auto id = Ask(context, login);
		std::lock_guard<std::mutex> guard(ids->lock);
		return ids->by_site.emplace(site, id).first->second;
	}

private:
	static string Ask(ClientContext &context, const Credentials &login) {
		const auto asking = LoginHttp::Open(context, login);
		const auto request = TenantInfoRequest(login.origin);
		const http::QueryCanceller canceller(context);
		string why;
		try {
			const auto answer = asking->Get(request, string(), canceller.Get());
			if (answer.status == 200) {
				return ParseTenantInfo(answer.body);
			}
			why = "HTTP " + std::to_string(answer.status) + " on " + request.method + " " + request.target;
		} catch (InterruptException &) {
			canceller.Check(); // knows why
			throw;
		} catch (IOException &e) {
			why = ErrorData(e).RawMessage();
		} catch (std::invalid_argument &e) {
			const string ours = "jira: ";
			why = e.what();
			why = why.compare(0, ours.size(), ours) == 0 ? why.substr(ours.size()) : why;
		}
		throw IOException(NoCloudId(login.secret_name, HostOf(login.origin), why));
	}

	std::mutex lock; // never held while a request is under way
	std::map<string, string> by_site;
};

//! With a token that the user wrote into the secret.
class StaticSiteLogin : public SiteLogin {
public:
	StaticSiteLogin(const Credentials &login, SiteBase base_p, const string &header)
	    : base(std::move(base_p)), identity(TokenIdentityOf(login)),
	      authenticator(std::make_shared<FixedLogin>(base.origin, header, identity)),
	      texts(std::make_shared<http::Redactor>()), bodies(std::make_shared<http::Redactor>()) {
		for (auto &redactor : {texts, bodies}) {
			redactor->Add(login.token);
			if (!login.email.empty()) {
				redactor->Add(login.email + ":" + login.token); // in base64: the header
			}
		}
		texts->Add(login.email);
	}

	const SiteBase &Base() const override {
		return base;
	}
	string TokenIdentity() const override {
		return identity;
	}
	string MemoryIdentity() const override {
		return identity;
	}
	std::shared_ptr<http::Authenticator> ForStatement(ClientContext &) override {
		return authenticator;
	}
	std::shared_ptr<http::Redactor> Texts() const override {
		return texts;
	}
	std::shared_ptr<http::Redactor> Bodies() const override {
		return bodies;
	}

private:
	const SiteBase base;
	const string identity;
	const std::shared_ptr<FixedLogin> authenticator;
	const std::shared_ptr<http::Redactor> texts, bodies;
};

} // namespace

string TokenIdentityOf(const Credentials &login) {
	datazoo::oauth2::LoginParts parts;
	parts.provider = login.provider;
	parts.site = login.origin.Base();
	parts.client_id = login.client_id;
	switch (LoginKindOf(login.provider)) {
	case LoginKind::API_TOKEN:
		parts.login = std::to_string(login.email.size()) + ":" + login.email + login.token;
		break;
	case LoginKind::SERVICE_ACCOUNT:
		parts.login = login.token;
		break;
	case LoginKind::CLIENT_CREDENTIALS:
		parts.login = login.client_secret;
		break;
	case LoginKind::BROWSER:
		parts.login = login.login_id;
		break;
	}
	return datazoo::oauth2::LoginIdentity(parts);
}

std::shared_ptr<LoginHttp> LoginHttp::Open(ClientContext &context, const Credentials &login) {
	return std::make_shared<AtlassianHttp>(context, login);
}

std::shared_ptr<SiteLogin> SiteLogin::Of(ClientContext &context, const Credentials &login) {
	switch (LoginKindOf(login.provider)) {
	case LoginKind::API_TOKEN:
		return std::make_shared<StaticSiteLogin>(login, SiteBase(login.origin),
		                                         "Basic " + http::Base64Encode(login.email + ":" + login.token));
	case LoginKind::SERVICE_ACCOUNT:
		return std::make_shared<StaticSiteLogin>(login, GatewayOf(HostsOf(login.origin), CloudIds::Of(context, login)),
		                                         "Bearer " + login.token);
	case LoginKind::CLIENT_CREDENTIALS:
	case LoginKind::BROWSER:
		break;
	}
	throw NotImplementedException("jira: the login of a site is not built yet (package 5L-b)");
}

} // namespace jira
} // namespace duckdb
