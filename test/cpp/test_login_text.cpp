// The texts L20 to L29 of docs/design/login.md, 1: each in full.
#include <catch2/catch_test_macros.hpp>

#include "jira_login_text.hpp"

#include <stdexcept>

using namespace duckdb::jira;
using datazoo::oauth2::LoginError;
using datazoo::oauth2::LoginProblem;
using datazoo::oauth2::OAuthError;

static LoginName Browser(const std::string &scope = "read:jira-work read:jira-user") {
	return {LoginKind::BROWSER, "acme", scope};
}
static LoginName Credentials() {
	return {LoginKind::CLIENT_CREDENTIALS, "acme", ""};
}
static LoginName Service() {
	return {LoginKind::SERVICE_ACCOUNT, "acme", ""};
}
static LoginName Token() {
	return {LoginKind::API_TOKEN, "acme", ""};
}

static OAuthError Code(const std::string &code, const std::string &words) {
	OAuthError out;
	out.code = code;
	out.description = words;
	return out;
}

TEST_CASE("the kind of a login by its provider", "[login_text]") {
	CHECK(LoginKindOf("api_token") == LoginKind::API_TOKEN);
	CHECK(LoginKindOf("service_account") == LoginKind::SERVICE_ACCOUNT);
	CHECK(LoginKindOf("oauth_client_credentials") == LoginKind::CLIENT_CREDENTIALS);
	CHECK(LoginKindOf("oauth_authorization_code") == LoginKind::BROWSER);
	CHECK_THROWS_AS(LoginKindOf("oauth"), std::invalid_argument);
	CHECK_THROWS_AS(LoginKindOf(""), std::invalid_argument);
}

TEST_CASE("L20: no login yet", "[login_text]") {
	CHECK(NoLoginYet("acme") == "jira: secret 'acme' has no login yet. Sign in: CALL jira_login('acme')");
	CHECK(NoLoginYet("it's") == "jira: secret 'it''s' has no login yet. Sign in: CALL jira_login('it''s')");
}

TEST_CASE("L21: the login of a browser has ended", "[login_text]") {
	for (const char *code : {"invalid_grant", "unauthorized_client"}) {
		const auto problem = std::string(code) == "invalid_grant" ? LoginProblem::NEEDS_LOGIN : LoginProblem::REFUSED;
		const LoginError error(problem, "the library's words", Code(code, "refresh_token is invalid"), 403);
		CHECK(LoginFailed(Browser(), error, false) ==
		      "jira: the login of secret 'acme' has expired or was revoked (" + std::string(code) +
		          ": refresh_token is invalid). Sign in again: CALL jira_login('acme')");
	}
	// no code: the token was used up before anything was asked, or the answer to the refresh was lost
	CHECK(LoginFailed(Browser(), LoginError(LoginProblem::NEEDS_LOGIN, "used up"), false) ==
	      "jira: the login of secret 'acme' has expired or was revoked. Sign in again: CALL jira_login('acme')");
	CHECK(LoginFailed(Browser(), LoginError(LoginProblem::LOST, "the answer of Atlassian to the refresh was lost"),
	                  true) == "jira: the login of secret 'acme' has expired or was revoked (the answer of Atlassian "
	                           "to the refresh was lost). Sign in again: CALL jira_login('acme')");
}

TEST_CASE("L23: no usable answer from the token endpoint", "[login_text]") {
	const LoginError refused(LoginProblem::UNAVAILABLE,
	                         "Atlassian gave no usable answer to the refresh (connection refused); try again later");
	CHECK(LoginFailed(Browser(), refused, false) ==
	      "jira: Atlassian gave no access token for secret 'acme' (connection refused). The login is still good; try "
	      "again later");
	const LoginError down(LoginProblem::UNAVAILABLE,
	                      "Atlassian gave no usable answer to the refresh (HTTP 503); try again later", OAuthError(),
	                      503);
	CHECK(LoginFailed(Browser(), down, true) ==
	      "jira: Atlassian gave no access token for secret 'acme' (HTTP 503). Try again within 10 minutes: the renewal "
	      "may have worked, and then the old login ends");
	const LoginError busy(LoginProblem::UNAVAILABLE, "words", Code("temporarily_unavailable", "later"), 503);
	CHECK(LoginFailed(Credentials(), busy, true) ==
	      "jira: Atlassian gave no access token for secret 'acme' (temporarily_unavailable: later). The login is still "
	      "good; try again later");
	const LoginError late(LoginProblem::DEADLINE, "no time left for the refresh at Atlassian (there is no time left)");
	CHECK(LoginFailed(Browser(), late, true) ==
	      "jira: Atlassian gave no access token for secret 'acme' (there is no time left). Try again within 10 "
	      "minutes: the renewal may have worked, and then the old login ends");
	const LoginError stopped(LoginProblem::CANCELLED, "the refresh at Atlassian was cancelled");
	CHECK(LoginFailed(Browser(), stopped, false) ==
	      "jira: Atlassian gave no access token for secret 'acme' (the refresh at Atlassian was cancelled). The login "
	      "is still good; try again later");
}

TEST_CASE("L24: the app or the credential is refused", "[login_text]") {
	const LoginError client(LoginProblem::REFUSED, "words", Code("invalid_client", "unknown client"), 401);
	const std::string expected = "jira: Atlassian refused the app of secret 'acme' (invalid_client: unknown client). "
	                             "Check CLIENT_ID and CLIENT_SECRET";
	CHECK(LoginFailed(Browser(), client, false) == expected);
	CHECK(LoginFailed(Credentials(), client, false) ==
	      "jira: Atlassian refused the credential of secret 'acme' (invalid_client: unknown client). Check CLIENT_ID "
	      "and CLIENT_SECRET");
	CHECK(LoginFailed(Credentials(), LoginError(LoginProblem::REFUSED, "words", Code("unauthorized_client", ""), 403),
	                  false) ==
	      "jira: Atlassian refused the credential of secret 'acme' (unauthorized_client). Check CLIENT_ID and CLIENT_SECRET");
	// there is no login to sign in to again
	CHECK(LoginFailed(Credentials(), LoginError(LoginProblem::NEEDS_LOGIN, "words", Code("invalid_grant", "no"), 403),
	                  false) ==
	      "jira: Atlassian refused the credential of secret 'acme' (invalid_grant: no). Check CLIENT_ID and CLIENT_SECRET");
	CHECK(LoginFailed(Credentials(), LoginError(LoginProblem::REFUSED, "words", OAuthError(), 403), false) ==
	      "jira: Atlassian refused the credential of secret 'acme' (HTTP 403). Check CLIENT_ID and CLIENT_SECRET");
}

TEST_CASE("L22: signed in again while a statement ran", "[login_text]") {
	CHECK(SignedInAgain("acme") ==
	      "jira: secret 'acme' was signed in again while this statement ran. Run the statement again");
	CHECK(SignedInAgain("acme", "IO Error: no space left.") ==
	      "jira: secret 'acme' was signed in again by another process, and this one cannot take the login over: IO "
	      "Error: no space left. Correct it, or restart DuckDB");
}

TEST_CASE("L29: a new token cannot be stored", "[login_text]") {
	CHECK(CannotStore("it's", "Permission denied.") ==
	      "jira: the access token of secret 'it''s' has ended, and a new one could not be stored: Permission denied. "
	      "Nothing was renewed, so the login is still good. Correct it and run the statement again");
}

TEST_CASE("L25: a scope is missing", "[login_text]") {
	CHECK(MissingScopeAdvice(Browser()) ==
	      "The login of secret 'acme' lacks a scope for this. It has: read:jira-work read:jira-user. Add the scope to "
	      "your app, CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then CALL jira_login('acme')");
	CHECK(MissingScopeAdvice(Browser("")) ==
	      "The login of secret 'acme' lacks a scope for this. Add the scope to your app, CREATE OR REPLACE the secret "
	      "with it in OAUTH_SCOPE, then CALL jira_login('acme')");
	const std::string administration = "The login of secret 'acme' lacks a scope for this. Add it to the token or "
	                                   "credential in Atlassian Administration";
	CHECK(MissingScopeAdvice(Service()) == administration);
	CHECK(MissingScopeAdvice(Credentials()) == administration);
}

TEST_CASE("L28: a token that was just made is refused", "[login_text]") {
	CHECK(RefusedLoginAdvice(Browser()) ==
	      "The site rejected the login of secret 'acme'. Sign in again: CALL jira_login('acme')");
	CHECK(RefusedLoginAdvice(Service()) ==
	      "The site rejected the login of secret 'acme'. Check its API_TOKEN; a token can be expired or revoked");
	CHECK(RefusedLoginAdvice(Credentials()) == "The site rejected the login of secret 'acme'. Check its CLIENT_ID and "
	                                           "CLIENT_SECRET; a credential can be expired or revoked");
	CHECK(RefusedLoginAdvice(Token()) == "The site rejected the login of secret 'acme'. Check its EMAIL and "
	                                     "API_TOKEN; a token can be expired or revoked");
	// an API token has no scopes that could be added
	CHECK(MissingScopeAdvice(Token()) == RefusedLoginAdvice(Token()));
}

TEST_CASE("L26: a writable catalog and a login that only reads", "[login_text]") {
	CHECK(OnlyReads(Browser()) ==
	      "ATTACH: the login of secret 'acme' may only read (read:jira-work read:jira-user). To change issues, add "
	      "write:jira-work to your app, CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then CALL "
	      "jira_login('acme')");
	CHECK(OnlyReads(Credentials()) == "ATTACH: the login of secret 'acme' may only read. To change issues, add "
	                                  "write:jira-work to the token or credential in Atlassian Administration");
}

TEST_CASE("L27: no cloud id", "[login_text]") {
	CHECK(NoCloudId("acme", "acme.atlassian.net", "status 404 with an empty body.") ==
	      "jira: cannot find the Atlassian site behind acme.atlassian.net: status 404 with an empty body. Check SITE of secret "
	      "'acme'");
}
