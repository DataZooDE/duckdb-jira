// One login on one site, shared by all catalogs of the DuckDB instance that use it.
#pragma once

#include <memory>

#include "datazoo/http_duckdb/paged_scan.hpp"
#include "duckdb.hpp"

#include "jira_site_api.hpp"

namespace duckdb {
namespace jira {

using datazoo::http::PagedScanOptions;
using datazoo::http::Response;

class SiteNames;   // jira_names.hpp
class SiteColumns; // jira_metadata.hpp

struct Credentials {
	std::string secret_name, provider, email, token;
	Origin origin;
};

struct Myself {
	std::string account_id, name, time_zone, locale;
};

class Site {
public:
	//! Defined in jira_site.cpp, like everything a Site keeps.
	struct State;
	explicit Site(std::unique_ptr<State> state);
	~Site();

	const Credentials &Login() const;
	const SiteApi &Api() const;
	//! One request until it is answered, for metadata: cancellable, checks external access. An answer that is not 2xx
	//! throws jira_error's text with the advice for its kind.
	Response Send(ClientContext &context, const Request &request);
	//! Kept for jira_metadata_ttl.
	Myself Me(ClientContext &context, bool fresh = false);
	//! Asks /myself now; error 5.
	void ProveLogin(ClientContext &context);
	//! X-Seraph-LoginReason; any thread.
	void CheckAnswer(const Response &answer) const;
	//! Parts, policy, login, redactor, owner, streams.
	PagedScanOptions ScanOptions(ClientContext &context);
	//! The lists of names of this site; lives as long as the Site.
	SiteNames &Names();
	//! The columns of its issues table, kept for MetadataOf; lives as long as the Site.
	SiteColumns &Columns();

private:
	std::unique_ptr<State> state;
};

shared_ptr<Site> SiteOf(ClientContext &context, const string &secret_name);
//! By host; none or several: an error.
string FindSecret(ClientContext &context, const string &attach_path);

} // namespace jira
} // namespace duckdb
