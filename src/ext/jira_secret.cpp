// CREATE SECRET (TYPE jira), and finding the secret of a site.
#include "jira_register.hpp"
#include "jira_site.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb_compat.hpp"

#include "datazoo/oauth2/loopback.hpp"

#include <algorithm>
#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

constexpr const char *SECRET_TYPE = "jira";
constexpr const char *DEFAULT_REDIRECT_URI = "http://localhost:65000/";
constexpr const char *DEFAULT_OAUTH_SCOPE = "read:jira-work read:jira-user"; //!< reading only

string Option(const CreateSecretInput &input, const char *key) {
	const auto entry = input.options.find(key);
	return entry == input.options.end() || entry->second.IsNull() ? string() : entry->second.ToString();
}

string Field(const KeyValueSecret &secret, const char *key) {
	Value value;
	return secret.TryGetValue(key, value) && !value.IsNull() ? value.ToString() : string();
}

bool IsLoopback(const Origin &origin) {
	return origin.host == "127.0.0.1" || origin.host == "localhost" || origin.host == "[::1]";
}

string Quoted(const string &name) {
	return KeywordHelper::RequiresQuotes(name) ? KeywordHelper::WriteQuotedAndEscaped(name, '"') : name;
}

//! SITE, which every provider takes and needs first.
string SiteOption(const CreateSecretInput &input) {
	auto site = Option(input, "site");
	if (site.empty()) {
		throw InvalidInputException("jira: SITE is required, for example SITE 'acme.atlassian.net'");
	}
	return site;
}

//! The secret of a site, with the site in it.
unique_ptr<KeyValueSecret> SecretOf(const CreateSecretInput &input, const string &site) {
	Origin origin;
	try {
		origin = ParseSite(site);
	} catch (std::invalid_argument &) {
		// without the text: a login can stand in it
		throw InvalidInputException("jira: SITE must be the address of a Jira site and nothing else, for example SITE "
		                            "'acme.atlassian.net'");
	}
	if (!origin.Secure() && !IsLoopback(origin)) {
		throw InvalidInputException("jira: SITE must use https://");
	}
	const auto scope = input.scope.empty() ? vector<string> {HostOf(origin)} : input.scope;
	auto secret = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);
	secret->secret_map["site"] = Value(origin.Base());
	return secret;
}

unique_ptr<BaseSecret> CreateApiToken(ClientContext &, CreateSecretInput &input) {
	const auto site = SiteOption(input), email = Option(input, "email"), token = Option(input, "api_token");
	if (email.empty()) {
		throw InvalidInputException(
		    "jira: EMAIL is required for provider api_token: the address of the Atlassian account "
		    "that made the token");
	}
	if (token.empty()) {
		throw InvalidInputException("jira: API_TOKEN is required for provider api_token (create one in your Atlassian "
		                            "account under Security, API tokens)");
	}
	auto secret = SecretOf(input, site);
	secret->secret_map["email"] = Value(email);
	secret->secret_map["api_token"] = Value(token);
	secret->redact_keys.insert("api_token");
	return std::move(secret);
}

unique_ptr<BaseSecret> CreateServiceAccount(ClientContext &, CreateSecretInput &input) {
	const auto site = SiteOption(input), token = Option(input, "api_token");
	if (token.empty()) {
		throw InvalidInputException("jira: API_TOKEN is required for provider service_account: a token of the service "
		                            "account, made in Atlassian Administration");
	}
	auto secret = SecretOf(input, site);
	secret->secret_map["api_token"] = Value(token);
	secret->redact_keys.insert("api_token");
	return std::move(secret);
}

//! The secret of an OAuth provider: CLIENT_ID and CLIENT_SECRET are needed. `where`: how one gets them.
unique_ptr<KeyValueSecret> ClientSecretOf(const CreateSecretInput &input, const string &site, const char *where) {
	for (const auto key : {"client_id", "client_secret"}) {
		if (Option(input, key).empty()) {
			throw InvalidInputException("jira: " + StringUtil::Upper(key) + " is required for provider " +
			                            duckdb_compat::Str(input.provider) + ": " + where);
		}
	}
	auto secret = SecretOf(input, site);
	secret->secret_map["client_id"] = Value(Option(input, "client_id"));
	secret->secret_map["client_secret"] = Value(Option(input, "client_secret"));
	secret->redact_keys.insert("client_secret");
	return secret;
}

unique_ptr<BaseSecret> CreateClientCredentials(ClientContext &, CreateSecretInput &input) {
	const auto site = SiteOption(input);
	return ClientSecretOf(input, site, "it was shown once, when the credential of the service account was made");
}

//! Where the browser comes back to: this computer, with a port that the app's callback URL can name.
bool IsUsableRedirect(const string &uri) {
	try {
		return datazoo::oauth2::ParseRedirect(uri).port != 0;
	} catch (std::invalid_argument &) {
		return false;
	}
}

unique_ptr<BaseSecret> CreateAuthorizationCode(ClientContext &, CreateSecretInput &input) {
	const auto site = SiteOption(input);
	auto secret =
	    ClientSecretOf(input, site, "Atlassian gives one to every app, under Settings in the developer console");
	auto redirect = Option(input, "redirect_uri"), scope = Option(input, "oauth_scope");
	if (redirect.empty()) {
		redirect = DEFAULT_REDIRECT_URI;
	}
	if (!IsUsableRedirect(redirect)) {
		throw InvalidInputException("jira: REDIRECT_URI must be an http:// address on this computer with a port, for "
		                            "example http://localhost:65000/, and the same as the callback URL of your app");
	}
	secret->secret_map["redirect_uri"] = Value(redirect);
	secret->secret_map["oauth_scope"] = Value(scope.empty() ? DEFAULT_OAUTH_SCOPE : scope);
	// jira_login writes them later, and what it writes is hidden from the start
	secret->redact_keys.insert("refresh_token");
	secret->redact_keys.insert("access_token");
	return std::move(secret);
}

} // namespace

Origin ParseSite(const string &text) {
	auto url = text;
	while (!url.empty() && url.back() == '/') {
		url.pop_back();
	}
	if (url.find("://") == string::npos) {
		const bool name = url.find_first_of(".:[") == string::npos;
		url = "https://" + url + (name ? ".atlassian.net" : "");
	}
	if (url.find_first_of("?#") != string::npos) {
		throw std::invalid_argument("more than an address");
	}
	const auto parsed = datazoo::http::ParseUrl(url);
	if (parsed.target != "/") {
		throw std::invalid_argument("more than an address");
	}
	return parsed.origin;
}

string HostOf(const Origin &origin) {
	const auto base = origin.Base();
	return base.substr(base.find("://") + 3);
}

bool IsTestSite(ClientContext &context, const Origin &origin) {
	Value allowed;
	return IsLoopback(origin) &&
	       duckdb_compat::TryGetContextSetting(context, "jira_allow_insecure_loopback", allowed) && !allowed.IsNull() &&
	       BooleanValue::Get(allowed);
}

Credentials ReadSecret(ClientContext &context, const string &secret_name) {
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	const auto entry = SecretManager::Get(context).GetSecretByName(transaction, secret_name);
	if (!entry || !entry->secret || entry->secret->GetType() != SECRET_TYPE) {
		throw InvalidInputException("jira: no secret named '" + secret_name + "' of TYPE jira");
	}
	auto &secret = dynamic_cast<const KeyValueSecret &>(*entry->secret);
	Credentials credentials;
	credentials.secret_name = secret_name;
	credentials.provider = duckdb_compat::Str(secret.GetProvider());
	credentials.email = Field(secret, "email");
	credentials.token = Field(secret, "api_token");
	credentials.origin = datazoo::http::ParseUrl(Field(secret, "site")).origin;
	credentials.client_id = Field(secret, "client_id");
	credentials.client_secret = Field(secret, "client_secret");
	credentials.redirect_uri = Field(secret, "redirect_uri");
	credentials.oauth_scope = Field(secret, "oauth_scope");
	// what jira_login wrote; the tokens change while a statement runs and are read where they are used
	credentials.login_id = Field(secret, "login_id");
	credentials.account_id = Field(secret, "account_id");
	credentials.cloud_id = Field(secret, "cloud_id");
	credentials.granted_scope = Field(secret, "granted_scope");
	if (!credentials.origin.Secure() && !IsTestSite(context, credentials.origin)) {
		throw InvalidInputException("jira: http:// on this computer needs SET jira_allow_insecure_loopback = true");
	}
	return credentials;
}

Origin ParseAttachPath(const string &path) {
	try {
		return ParseSite(path);
	} catch (std::invalid_argument &) {
		throw BinderException("ATTACH needs the address of a Jira site and nothing else, for example ATTACH "
		                      "'acme.atlassian.net' AS j (TYPE jira)");
	}
}

string FindSecret(ClientContext &context, const string &attach_path) {
	const auto wanted = ParseAttachPath(attach_path);
	// without a scheme the path names a host; the scheme is the secret's
	const bool any_scheme = attach_path.find("://") == string::npos;
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto best = NumericLimits<int64_t>::Minimum();
	vector<string> names;
	for (auto &entry : SecretManager::Get(context).AllSecrets(transaction)) {
		auto secret = dynamic_cast<const KeyValueSecret *>(entry.secret.get());
		if (!secret || secret->GetType() != SECRET_TYPE) {
			continue;
		}
		// it is for this site, as a login never goes to another one, and its scope covers it
		const auto own = datazoo::http::ParseUrl(Field(*secret, "site")).origin;
		if (any_scheme ? HostOf(own) != HostOf(wanted) : own != wanted) {
			continue;
		}
		const auto score = secret->MatchScore(HostOf(own));
		if (score == NumericLimits<int64_t>::Minimum() || score < best) {
			continue;
		}
		if (score > best) {
			best = score;
			names.clear();
		}
		names.push_back(duckdb_compat::Str(secret->GetName()));
	}
	std::sort(names.begin(), names.end());
	names.erase(std::unique(names.begin(), names.end()), names.end()); // of two storages
	if (names.empty()) {
		throw BinderException("no Jira secret for " + HostOf(wanted) +
		                      ". Create one: CREATE SECRET (TYPE jira, SITE '" + HostOf(wanted) +
		                      "', EMAIL '...', API_TOKEN '...')");
	}
	if (names.size() > 1) {
		throw BinderException("several Jira secrets for " + HostOf(wanted) + ": " + StringUtil::Join(names, ", ") +
		                      ". Name one: ATTACH '" + attach_path + "' AS j (TYPE jira, SECRET " + Quoted(names[0]) +
		                      ")");
	}
	return names[0];
}

void RegisterSecrets(ExtensionLoader &loader) {
	SecretType type;
	type.name = SECRET_TYPE;
	type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	type.default_provider = "api_token";
	loader.RegisterSecretType(type);

	const auto provider = [&](const char *name, create_secret_function_t create, const vector<const char *> &options) {
		CreateSecretFunction function = {SECRET_TYPE, name, create, {}};
		for (const auto option : options) {
			function.named_parameters[option] = LogicalType::VARCHAR;
		}
		loader.RegisterFunction(function);
	};
	provider("api_token", CreateApiToken, {"site", "email", "api_token"});
	provider("service_account", CreateServiceAccount, {"site", "api_token"});
	provider("oauth_client_credentials", CreateClientCredentials, {"site", "client_id", "client_secret"});
	provider("oauth_authorization_code", CreateAuthorizationCode,
	         {"site", "client_id", "client_secret", "redirect_uri", "oauth_scope"});
}

} // namespace jira
} // namespace duckdb
