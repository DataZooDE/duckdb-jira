// What an ATTACH says, for every function that is given the name of a catalog.
#pragma once

#include "duckdb.hpp"

#include "jira_decode.hpp"
#include "jira_ids.hpp"
#include "jira_request_rules.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

struct AttachOptions {
	Access access = Access::READ_ONLY;
	ProjectScope projects;
	RichText rich_text = RichText::TEXT;
};

struct Attached {
	shared_ptr<Site> site;
	AttachOptions options;
	string name;
};

//! Throws if it is no Jira catalog.
Attached AttachedAs(ClientContext &context, const string &catalog);
//! ATTACH '<site>' AS <name> (TYPE jira, SECRET j, ...), with every option of the present one.
//! Until slice 6, for every way to write: no ATTACH to copy, as this version refuses it (SuggestAttach is for then).
string WritingNotBuilt(const string &catalog);
string SuggestAttach(const Attached &present, const string &name, Access access);

} // namespace jira
} // namespace duckdb
