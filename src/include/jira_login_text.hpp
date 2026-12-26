// What an error of a login says: the texts L20 to L29 of docs/design/login.md, 1. No DuckDB.
#pragma once

#include <string>

#include "datazoo/oauth2/token_answer.hpp"

#include "jira_next_step.hpp"

namespace duckdb {
namespace jira {

enum class LoginKind { API_TOKEN, SERVICE_ACCOUNT, CLIENT_CREDENTIALS, BROWSER };
//! Of the name of a provider; throws std::invalid_argument for another one.
LoginKind LoginKindOf(const std::string &provider);

//! Whose login a text is about.
struct LoginName {
	LoginKind kind = LoginKind::API_TOKEN;
	std::string secret;
	std::string granted_scope; //!< BROWSER only
};

//! Why there is no access token, and what helps: for a statement `advice`, for a COMMIT `next`.
struct LoginTrouble {
	std::string reason;
	std::string advice;
	NextStep next;
	//! For a statement: "jira: <reason>. <advice>"
	std::string Text() const;
};

//! L20
std::string NoLoginYet(const std::string &secret);
//! L21, L23, L24. `may_be_out`: a refresh can have arrived without a usable answer (none, or a 5xx), so the refresh
//! token may be used up. unauthorized_client for a refresh is L21.
LoginTrouble LoginFailed(const LoginName &name, const datazoo::oauth2::LoginError &error, bool may_be_out);
//! L22. `why`: why DuckDB's copy of the secret could not take the new login over; empty: it did.
LoginTrouble SignedInAgain(const std::string &secret, const std::string &why = std::string());
//! Like L22, but nobody has signed in since.
LoginTrouble SecretChanged(const std::string &secret);
//! L29. `why`: DuckDB's words.
LoginTrouble CannotStore(const std::string &secret, const std::string &why);
//! L29 after a renewal: the good tokens are in this process only.
LoginTrouble NotStored(const std::string &secret, const std::string &why);

//! These three are the last sentence of a text that begins "Jira 401 on GET ...".
//! L25
std::string MissingScopeAdvice(const LoginName &name);
//! L28, and today's text for API_TOKEN
std::string RefusedLoginAdvice(const LoginName &name);
//! The same for a COMMIT.
NextStep AfterRefusedLogin(const LoginName &name);
//! L26, whole
std::string OnlyReads(const LoginName &name);
//! L27
std::string NoCloudId(const std::string &secret, const std::string &host, const std::string &why);

} // namespace jira
} // namespace duckdb
