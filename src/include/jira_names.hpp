// The site's lists of names and /jql/parse, for the translation of filters.
#pragma once

#include <map>
#include <memory>

#include "duckdb.hpp"

#include "jira_encode.hpp"
#include "jira_filter.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

//! The users that a statement names, as Jira takes only their ids. For one statement: the list is read once, and only
//! if a name was written.
class UserNames {
public:
	//! Puts the ids of the names into the value of a column of users; one that has ids already stays as it is.
	//! False with a mistake, as EncodeField has it. Throws if the list cannot be read.
	bool Resolve(ClientContext &context, Site &site, const FieldColumn &column, WrittenValue &value, string &mistake);

private:
	bool Find(ClientContext &context, Site &site, const string &name, WrittenValue::Part &id, string &mistake);

	bool read = false, forbidden = false;
	std::map<string, vector<string>> active; //!< name shown to the ids of all accounts that show it
};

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
