// CREATE SECRET (TYPE jira), and finding the secret of a site.
#include "jira_register.hpp"
#include "jira_site.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

constexpr const char *SECRET_TYPE = "jira";

string Option(const CreateSecretInput &input, const char *key) {
	const auto entry = input.options.find(key);
	return entry == input.options.end() || entry->second.IsNull() ? string() : entry->second.ToString();
}

string Field(const KeyValueSecret &secret, const char *key) {
	Value value;
	return secret.TryGetValue(key, value) && !value.IsNull() ? value.ToString() : string();
}

//! acme, acme.atlassian.net or https://acme.atlassian.net. Throws std::invalid_argument for anything with more in it.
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

bool IsLoopback(const Origin &origin) {
	return origin.host == "127.0.0.1" || origin.host == "localhost" || origin.host == "[::1]";
}

//! What a user calls the site: its host, with a port only if it has one.
string HostOf(const Origin &origin) {
	const auto base = origin.Base();
	return base.substr(base.find("://") + 3);
}

string Quoted(const string &name) {
	return KeywordHelper::RequiresQuotes(name) ? KeywordHelper::WriteQuotedAndEscaped(name, '"') : name;
}

unique_ptr<BaseSecret> CreateApiToken(ClientContext &, CreateSecretInput &input) {
	const auto site = Option(input, "site"), email = Option(input, "email"), token = Option(input, "api_token");
	if (site.empty()) {
		throw InvalidInputException("jira: SITE is required, for example SITE 'acme.atlassian.net'");
	}
	if (email.empty()) {
		throw InvalidInputException(
		    "jira: EMAIL is required for provider api_token: the address of the Atlassian account "
		    "that made the token");
	}
	if (token.empty()) {
		throw InvalidInputException("jira: API_TOKEN is required for provider api_token (create one in your Atlassian "
		                            "account under Security, API tokens)");
	}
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
	secret->secret_map["email"] = Value(email);
	secret->secret_map["api_token"] = Value(token);
	secret->redact_keys.insert("api_token");
	return std::move(secret);
}

} // namespace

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
	Value allowed;
	if (!credentials.origin.Secure() &&
	    !(IsLoopback(credentials.origin) &&
	      duckdb_compat::TryGetContextSetting(context, "jira_allow_insecure_loopback", allowed) && !allowed.IsNull() &&
	      BooleanValue::Get(allowed))) {
		throw InvalidInputException("jira: http:// on this computer needs SET jira_allow_insecure_loopback = true");
	}
	return credentials;
}

string FindSecret(ClientContext &context, const string &attach_path) {
	Origin wanted;
	try {
		wanted = ParseSite(attach_path);
	} catch (std::invalid_argument &) {
		throw BinderException("ATTACH needs the address of a Jira site and nothing else, for example ATTACH "
		                      "'acme.atlassian.net' AS j (TYPE jira)");
	}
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

	CreateSecretFunction api_token = {SECRET_TYPE, "api_token", CreateApiToken, {}};
	api_token.named_parameters["site"] = LogicalType::VARCHAR;
	api_token.named_parameters["email"] = LogicalType::VARCHAR;
	api_token.named_parameters["api_token"] = LogicalType::VARCHAR;
	loader.RegisterFunction(api_token);
}

} // namespace jira
} // namespace duckdb
