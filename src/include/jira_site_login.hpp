// The login of a Site while something runs: a header for each request, and a new token when one ends
// (docs/design/login.md, 3 and 5).
#pragma once

#include <memory>

#include "datazoo/http/exchange.hpp"
#include "datazoo/http/redactor.hpp"
#include "datazoo/oauth2/grants.hpp"
#include "duckdb.hpp"

#include "jira_gateway.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! Requests about a login, outside of any Site: to the token endpoint, for the cloud id, for the first /myself. With
//! the rules of Site::Ask: external access, CA file, pauses, HTTP log. Holds what TokenAccess refers to.
class LoginHttp {
public:
	//! Throws if external access is off or the CA file cannot be read. After that no context is needed.
	static std::shared_ptr<LoginHttp> Open(ClientContext &context, const Credentials &login);
	virtual ~LoginHttp() = default;

	virtual const AtlassianHosts &Hosts() const = 0;
	//! For ExchangeCode and the grants. Valid as long as this object.
	virtual datazoo::oauth2::TokenAccess Token() = 0;
	//! One read, with "Bearer <bearer>" or without a login if it is empty. Any status comes back; no answer: throws.
	virtual Response Get(const Request &request, const string &bearer, const datazoo::http::Canceller &canceller) = 0;
	//! Knows the client secret, and every token that came through here.
	virtual std::shared_ptr<datazoo::http::Redactor> Redactor() const = 0;
};

//! One per Site. The tokens themselves are in the TokenStore of the process, by TokenIdentity. When the last SiteLogin
//! of an identity goes, they are forgotten, unless they could not be stored yet.
class SiteLogin {
public:
	static std::shared_ptr<SiteLogin> Of(ClientContext &context, const Credentials &login);
	virtual ~SiteLogin() = default;

	//! Where the requests go. Service account and client credentials: asks the site for its cloud id, once per
	//! instance.
	virtual const SiteBase &Base() const = 0;
	//! The login itself. SameLogin and CheckSecret compare it; it is also the pool's.
	virtual string TokenIdentity() const = 0;
	//! What may be remembered together: names, columns, own changes.
	virtual string MemoryIdentity() const = 0;

	//! For one statement or COMMIT; may outlive it and this object. Authorization() throws a DuckDB exception with a
	//! text of jira_login_text.hpp, or InterruptException. In a COMMIT it is asked before a change counts as sent.
	virtual std::shared_ptr<datazoo::http::Authenticator> ForStatement(ClientContext &context) = 0;

	//! For texts: tokens, secrets, e-mail address. Learns each new token before it is used.
	virtual std::shared_ptr<datazoo::http::Redactor> Texts() const = 0;
	//! For bodies: the same without the e-mail address, which can be a value there.
	virtual std::shared_ptr<datazoo::http::Redactor> Bodies() const = 0;
};

} // namespace jira
} // namespace duckdb
