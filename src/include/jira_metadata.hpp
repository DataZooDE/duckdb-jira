// The columns of the issues table: immutable once published, replaced as a whole.
#pragma once

#include <memory>

#include "duckdb.hpp"

#include "jira_columns.hpp"
#include "jira_decode.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

struct Metadata {
	vector<FieldColumn> columns; // issues; "id" and "key" first
	vector<LogicalType> types;
	uint64_t generation = 0;
};

//! One per Site (Site::Columns()): what MetadataOf keeps for jira_metadata_ttl, for each RichText. Any thread.
class SiteColumns {
public:
	SiteColumns();
	~SiteColumns();

private:
	friend shared_ptr<const Metadata> MetadataOf(ClientContext &context, Site &site, RichText rich_text, bool fresh);
	//! Defined in jira_metadata.cpp.
	struct State;
	std::unique_ptr<State> state;
};

shared_ptr<const Metadata> MetadataOf(ClientContext &context, Site &site, RichText rich_text, bool fresh = false);

} // namespace jira
} // namespace duckdb
