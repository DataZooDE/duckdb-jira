// One login on one site, shared by all catalogs of the DuckDB instance that use it.
//
// A Site is a handle under the name of one secret. What is remembered (the user, names, columns) belongs to the login,
// so two secrets with the same site, address and token share it; it stays until the DuckDB instance is closed. Pauses
// and the number of requests at a time belong to the address of the site and to the process. A changed secret is
// another login: a catalog asks PresentSite for each statement, and a Site whose secret has changed sends nothing more.
#pragma once

#include <functional>
#include <memory>

#include "datazoo/http_duckdb/paged_scan.hpp"
#include "duckdb.hpp"

#include "jira_recent.hpp"
#include "jira_site_api.hpp"

namespace duckdb {
namespace jira {

using datazoo::http::PagedScanOptions;
using datazoo::http::Response;

class SiteNames;    // jira_names.hpp
class SiteColumns;  // jira_metadata.hpp
struct CommitParts; // jira_site_write.hpp

//! What the user wrote into the secret, and who has signed in. The tokens of a browser login are not here: they change
//! while a statement runs (jira_stored_login.hpp).
struct Credentials {
	std::string secret_name, provider, email, token;
	Origin origin;
	std::string client_id, client_secret, redirect_uri, oauth_scope; //!< the OAuth providers; filled by package 5S
	std::string login_id, account_id, cloud_id, granted_scope;       //!< written by jira_login; empty before
};

struct Myself {
	std::string account_id, name, time_zone, locale;
};

//! Any thread may call any member; those with a context only while its query runs.
class Site {
public:
	//! Defined in jira_site.cpp, like everything a Site keeps.
	struct State;
	explicit Site(std::unique_ptr<State> state);
	~Site();

	//! Its origin is what the user calls the site; requests go to Base().
	const Credentials &Login() const;
	//! For CloudWriteApi: the site, or the gateway with its cloud id.
	const SiteBase &Base() const;
	const SiteApi &Api() const;
	//! One request until it is answered, for metadata: cancellable, checks external access. An answer that is not 2xx
	//! throws jira_error's text with the advice for its kind.
	Response Send(ClientContext &context, const Request &request);
	//! Send without the last sentence: any answer of the site comes back, whatever its status.
	Response Ask(ClientContext &context, const Request &request);
	//! Ask that also hands back why there is no answer, for a caller that can ask for less; `adjust` adds to the
	//! policy.
	datazoo::http::Outcome Try(ClientContext &context, const Request &request,
	                           const std::function<void(datazoo::http::Policy &)> &adjust);
	//! Kept for jira_metadata_ttl.
	Myself Me(ClientContext &context, bool fresh = false);
	//! The answer to Api().Myself(), for Me from now on. Throws like CheckAnswer.
	Myself ReadMyself(Response &answer);

	//! An answer that brought nothing is only believed if it names the user of /myself (X-AACCOUNTID). False: the
	//! header is missing, or names somebody else, or /myself was not asked yet. Then call ProveLogin once, after the
	//! last such answer and before the last rows are reported. Sends nothing.
	bool Proven(const Response &answer) const;
	//! Asks /myself now; error 5. `answered_as`: X-AACCOUNTID of the answer that was not proven, if it had one: an
	//! error if /myself still names another user.
	void ProveLogin(ClientContext &context, const std::string &answered_as = std::string());

	//! X-Seraph-LoginReason.
	void CheckAnswer(const Response &answer) const;
	//! What Send checks, for the pages of a scan: an answer that is not 2xx, not JSON or for nobody throws. Nobody
	//! reads a body before this: it replaces half characters in JSON (jira_surrogates.hpp), which would make all of it
	//! unreadable.
	//! `may_repeat` false: for a change that can have been made, so no advice to try again.
	void CheckAnswer(const Request &request, Response &answer, bool may_repeat = true) const;
	//! For PageSource::Failed: throws why there is no answer.
	[[noreturn]] void NoAnswer(const Request &request, const datazoo::http::Outcome &outcome) const;

	//! Parts, policy, login, redactor, owner, streams. Whoever adds to policy.give_up or policy.observe calls what is
	//! there; whoever needs more kept alive puts this owner into the own one. Throws if the site asked for a pause that
	//! is longer than jira_max_retry_wait.
	PagedScanOptions ScanOptions(ClientContext &context);
	//! The lists of names of this site; lives as long as the Site.
	SiteNames &Names();
	//! The columns of its issues table, kept for MetadataOf; lives as long as the Site.
	SiteColumns &Columns();
	//! The issues that this login changed lately, through any catalog of the instance; lives as long as the Site.
	RecentIssues &Recent();

	//! The same user with the same token on the same site, whatever the names of the secrets. Two logins in one
	//! transaction are an error: a COMMIT sends with one.
	bool SameLogin(const Site &other) const;
	//! Takes the login out of a text: for every text of the site after its JSON was decoded. May outlive the Site.
	std::function<std::string(const std::string &)> Redactor() const;
	//! For SiteWriter: everything a COMMIT reads outside of Jira. It asks for no secret, as no transaction is active
	//! then. Throws if nothing can be sent.
	CommitParts ForCommit(ClientContext &context) const;

private:
	std::unique_ptr<State> state;
};

//! acme, acme.atlassian.net or https://acme.atlassian.net. Throws std::invalid_argument for anything with more in it.
Origin ParseSite(const string &text);
//! What a user calls the site: its host, with a port only if it has one.
string HostOf(const Origin &origin);
//! On this computer, and jira_allow_insecure_loopback is on.
bool IsTestSite(ClientContext &context, const Origin &origin);
//! The secret as it is now.
Credentials ReadSecret(ClientContext &context, const string &secret_name);
shared_ptr<Site> SiteOf(ClientContext &context, const string &secret_name);
//! For each statement on an attached catalog, when it is bound and again when it starts (it may have been prepared long
//! ago): the login that its secret holds now. An error if that is for another site, user or provider than `attached`.
shared_ptr<Site> PresentSite(ClientContext &context, const Site &attached);
//! ParseSite for the path of an ATTACH. The error does not repeat the path, which can hold a login.
Origin ParseAttachPath(const string &path);
//! By host; none or several: an error.
string FindSecret(ClientContext &context, const string &attach_path);

} // namespace jira
} // namespace duckdb
