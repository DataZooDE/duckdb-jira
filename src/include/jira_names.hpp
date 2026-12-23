// The site's lists of names and /jql/parse, for the translation of filters.
#pragma once

#include <memory>

#include "duckdb.hpp"

#include "jira_filter.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! One per Site (Site::Names()); lists younger than 60 s are used again.
class SiteNames {
public:
	SiteNames();
	~SiteNames();

	//! Loads only the lists these filters need.
	SiteFacts Facts(ClientContext &context, Site &site, const vector<Pred> &filters);
	//! Which of the terms Jira can resolve; the verdicts are kept for jira_metadata_ttl.
	vector<bool> Check(ClientContext &context, Site &site, const vector<string> &terms);
	//! jira_refresh_metadata
	void Clear();

private:
	//! Defined in jira_names.cpp.
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
