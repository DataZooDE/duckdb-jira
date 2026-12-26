// What an error of a login says: the texts L20 to L29 of docs/design/login.md, 1. No DuckDB.
#pragma once

#include <string>

#include "datazoo/oauth2/token_answer.hpp"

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

//! L20
std::string NoLoginYet(const std::string &secret);
//! L21, L23, L24. `may_be_out`: a refresh can have arrived without a usable answer (none, or a 5xx), so the refresh
//! token may be used up. unauthorized_client for a refresh is L21.
std::string LoginFailed(const LoginName &name, const datazoo::oauth2::LoginError &error, bool may_be_out);
//! L22. `why`: why DuckDB's copy of the secret could not take the new login over; empty: it did.
std::string SignedInAgain(const std::string &secret, const std::string &why = std::string());
//! L29. `why`: DuckDB's words.
std::string CannotStore(const std::string &secret, const std::string &why);

//! These three are the last sentence of a text that begins "Jira 401 on GET ...".
//! L25
std::string MissingScopeAdvice(const LoginName &name);
//! L28, and today's text for API_TOKEN
std::string RefusedLoginAdvice(const LoginName &name);
//! L26, whole
std::string OnlyReads(const LoginName &name);
//! L27
std::string NoCloudId(const std::string &secret, const std::string &host, const std::string &why);

} // namespace jira
} // namespace duckdb
