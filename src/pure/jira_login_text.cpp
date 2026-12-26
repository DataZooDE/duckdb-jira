// What an error of a login says: the texts L20 to L29 of docs/design/login.md, 1.
#include "jira_login_text.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

using datazoo::oauth2::LoginError;
using datazoo::oauth2::LoginProblem;

//! As SQL text: the name can be copied into CALL jira_login(...).
std::string Quoted(const std::string &name) {
	std::string out = "'";
	for (auto c : name) {
		out += c == '\'' ? std::string("''") : std::string(1, c);
	}
	return out + "'";
}

//! Words of somebody else, in the middle of a text of ours.
std::string Words(std::string text) {
	while (!text.empty() && (text.back() == '.' || text.back() == ' ' || text.back() == '\n')) {
		text.pop_back();
	}
	return text;
}

std::string SignIn(const std::string &secret) {
	return "CALL jira_login(" + Quoted(secret) + ")";
}

//! "invalid_grant: <words>" without OAuthError::Text(), so that the unit tests need no token parser.
std::string CodeOf(const LoginError &error) {
	const auto &e = error.error;
	return e.code.empty() || e.description.empty() ? e.code : e.code + ": " + Words(e.description);
}

std::string Status(const LoginError &error) {
	return "HTTP " + std::to_string(error.status);
}

//! Why there is no token: the site's code, its status, or what the library put into brackets.
std::string Reason(const LoginError &error) {
	if (!error.error.code.empty()) {
		return CodeOf(error);
	}
	if (error.status != 0) {
		return Status(error);
	}
	const std::string text = error.what();
	const auto open = text.find(" (");
	const auto close = text.rfind(')');
	const bool bracket = open != std::string::npos && close != std::string::npos && close > open + 2;
	return Words(bracket ? text.substr(open + 2, close - open - 2) : text);
}

LoginTrouble Ended(const std::string &secret, const std::string &why) {
	const auto fix = "Sign in again: " + SignIn(secret);
	return {"the login of secret " + Quoted(secret) + " has expired or was revoked" +
	            (why.empty() ? "" : " (" + why + ")"),
	        fix,
	        {fix, ""}};
}

LoginTrouble AppRefused(const LoginName &name, const LoginError &error) {
	// a service account has a credential of its own and no app
	const char *const whose = name.kind == LoginKind::CLIENT_CREDENTIALS ? "credential" : "app";
	const std::string fix = "Check CLIENT_ID and CLIENT_SECRET";
	return {"Atlassian refused the " + std::string(whose) + " of secret " + Quoted(name.secret) + " (" +
	            (error.error.code.empty() ? Status(error) : CodeOf(error)) + ")",
	        fix,
	        {fix, ""}};
}

//! For the two service account providers: the scopes are not the extension's to ask for.
const char *const ADMINISTRATION = "the token or credential in Atlassian Administration";

std::string NewScope(const std::string &secret) {
	return "CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then " + SignIn(secret);
}

} // namespace

LoginKind LoginKindOf(const std::string &provider) {
	if (provider == "api_token") {
		return LoginKind::API_TOKEN;
	}
	if (provider == "service_account") {
		return LoginKind::SERVICE_ACCOUNT;
	}
	if (provider == "oauth_client_credentials") {
		return LoginKind::CLIENT_CREDENTIALS;
	}
	if (provider == "oauth_authorization_code") {
		return LoginKind::BROWSER;
	}
	throw std::invalid_argument("jira: unknown provider " + provider);
}

std::string NoLoginYet(const std::string &secret) {
	return "jira: secret " + Quoted(secret) + " has no login yet. Sign in: " + SignIn(secret);
}

std::string LoginTrouble::Text() const {
	return "jira: " + reason + ". " + advice;
}

LoginTrouble LoginFailed(const LoginName &name, const LoginError &error, bool may_be_out) {
	const bool browser = name.kind == LoginKind::BROWSER;
	switch (error.problem) {
	case LoginProblem::NEEDS_LOGIN:
		return browser ? Ended(name.secret, CodeOf(error)) : AppRefused(name, error);
	case LoginProblem::LOST:
		return browser ? Ended(name.secret, Words(error.what())) : AppRefused(name, error);
	case LoginProblem::REFUSED:
		// Atlassian says this of a refresh token that it does not take any more
		if (browser && error.error.code == "unauthorized_client") {
			return Ended(name.secret, CodeOf(error));
		}
		return AppRefused(name, error);
	case LoginProblem::UNAVAILABLE:
	case LoginProblem::CANCELLED:
	case LoginProblem::DEADLINE:
		break;
	}
	const auto reason = "Atlassian gave no access token for secret " + Quoted(name.secret) + " (" + Reason(error) + ")";
	// only a refresh uses something up
	if (browser && may_be_out) {
		const std::string when = " within 10 minutes: the renewal may have worked, and then the old login ends";
		return {reason, "Try again" + when, {"", when}};
	}
	return {reason, "The login is still good; try again later", {"", " later: the login is still good"}};
}

LoginTrouble SignedInAgain(const std::string &secret, const std::string &why) {
	const auto head = "secret " + Quoted(secret) + " was signed in again ";
	if (why.empty()) {
		return {head + "while this statement ran", "Run the statement again", {}};
	}
	return {head + "by another process, and this one cannot take the login over: " + Words(why),
	        "Correct it, or restart DuckDB",
	        {"Correct it", ""}};
}

LoginTrouble SecretChanged(const std::string &secret) {
	return {
	    "secret " + Quoted(secret) + " was changed after this statement had read it", "Run the statement again", {}};
}

LoginTrouble CannotStore(const std::string &secret, const std::string &why) {
	return {"the access token of secret " + Quoted(secret) + " has ended, and a new one could not be stored: " +
	            Words(why) + ". Nothing was renewed, so the login is still good",
	        "Correct it and run the statement again",
	        {"Correct it", ""}};
}

LoginTrouble NotStored(const std::string &secret, const std::string &why) {
	const std::string fix = "It is only in this DuckDB process: correct that", when = " before you close DuckDB";
	return {"the login of secret " + Quoted(secret) + " was renewed but could not be stored: " + Words(why),
	        fix + " and run the statement again" + when,
	        {fix, when}};
}

std::string MissingScopeAdvice(const LoginName &name) {
	const auto head = "The login of secret " + Quoted(name.secret) + " lacks a scope for this. ";
	switch (name.kind) {
	case LoginKind::API_TOKEN:
		return RefusedLoginAdvice(name);
	case LoginKind::SERVICE_ACCOUNT:
	case LoginKind::CLIENT_CREDENTIALS:
		return head + "Add it to " + ADMINISTRATION;
	case LoginKind::BROWSER:
		break;
	}
	const auto has = name.granted_scope.empty() ? "" : "It has: " + name.granted_scope + ". ";
	return head + has + "Add the scope to your app, " + NewScope(name.secret);
}

std::string RefusedLoginAdvice(const LoginName &name) {
	const auto head = "The site rejected the login of secret " + Quoted(name.secret) + ". ";
	switch (name.kind) {
	case LoginKind::API_TOKEN:
		return head + "Check its EMAIL and API_TOKEN; a token can be expired or revoked";
	case LoginKind::SERVICE_ACCOUNT:
		return head + "Check its API_TOKEN; a token can be expired or revoked";
	case LoginKind::CLIENT_CREDENTIALS:
		return head + "Check its CLIENT_ID and CLIENT_SECRET; a credential can be expired or revoked";
	case LoginKind::BROWSER:
		break;
	}
	return head + "Sign in again: " + SignIn(name.secret);
}

NextStep AfterRefusedLogin(const LoginName &name) {
	switch (name.kind) {
	case LoginKind::API_TOKEN:
		return {"Check its EMAIL and API_TOKEN", ""};
	case LoginKind::SERVICE_ACCOUNT:
		return {"Check its API_TOKEN", ""};
	case LoginKind::CLIENT_CREDENTIALS:
		return {"Check its CLIENT_ID and CLIENT_SECRET", ""};
	case LoginKind::BROWSER:
		break;
	}
	return {"Sign in again: " + SignIn(name.secret), ""};
}

std::string OnlyReads(const LoginName &name) {
	auto out = "ATTACH: the login of secret " + Quoted(name.secret) + " may only read";
	if (!name.granted_scope.empty()) {
		out += " (" + name.granted_scope + ")";
	}
	out += ". To change issues, add write:jira-work to ";
	if (name.kind == LoginKind::BROWSER) {
		return out + "your app, " + NewScope(name.secret);
	}
	return out + ADMINISTRATION;
}

std::string NoCloudId(const std::string &secret, const std::string &host, const std::string &why) {
	return "jira: cannot find the Atlassian site behind " + host + ": " + Words(why) + ". Check SITE of secret " +
	       Quoted(secret);
}

} // namespace jira
} // namespace duckdb
